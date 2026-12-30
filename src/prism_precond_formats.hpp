#ifndef PRISM_PRECOND_FORMATS_HPP
#define PRISM_PRECOND_FORMATS_HPP

#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <algorithm>
#include <array>

#include "prism_buf.hpp"
#include "prism_precond.hpp"
#include "prism_codecs.hpp"

namespace prism {
namespace precond_fmt {

enum FormatId : uint8_t {
    FMT_NONE       = 0,
    FMT_WAV_LPC    = 1,
    FMT_CSV_COL    = 2,
    FMT_FASTQ      = 3,
    FMT_FLOAT_BP   = 4,
    FMT_SQLITE     = 5,
    FMT_PDF_STREAM = 6,
    FMT_PARQUET       = 7,
    FMT_GIT_OBJ       = 8,
    FMT_GZIP_PREFLATE = 9,
    FMT_DDS_BCN = 11,
    FMT_DEX = 12,
    FMT_TTF_FONT = 13,
    FMT_MESH_3D = 14,
    FMT_SOURCEMAP = 15,
    FMT_PE_SPLIT = 16,
    FMT_PNG_PREFLATE = 17,
    FMT_UTF16_SPLIT = 18,
    FMT_BMP_YCOCG = 19,
};

struct SfpResult {
    bool applied = false;
    uint8_t fmt_id = FMT_NONE;
    uint8_t inner_codec = 5; // 0 = BSC, 5 = LZMA2
    ByteVec data;
};

inline uint16_t rd_le16(const uint8_t* p) {
    uint16_t v; std::memcpy(&v, p, 2); return v;
}
inline uint32_t rd_le32(const uint8_t* p) {
    uint32_t v; std::memcpy(&v, p, 4); return v;
}
inline uint64_t rd_le64(const uint8_t* p) {
    uint64_t v; std::memcpy(&v, p, 8); return v;
}
inline uint16_t rd_be16(const uint8_t* p) {
    return (static_cast<uint16_t>(p[0]) << 8) | p[1];
}
inline uint32_t rd_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
inline void wr_le16(ByteVec& out, uint16_t v) {
    size_t sz = out.size();
    out.resize(sz + 2);
    std::memcpy(out.data() + sz, &v, 2);
}
inline void wr_le32(ByteVec& out, uint32_t v) {
    size_t sz = out.size();
    out.resize(sz + 4);
    std::memcpy(out.data() + sz, &v, 4);
}
inline void wr_le64(ByteVec& out, uint64_t v) {
    size_t sz = out.size();
    out.resize(sz + 8);
    std::memcpy(out.data() + sz, &v, 8);
}

inline size_t fast_probe_comp_size(const uint8_t* data, size_t len, bool use_bsc, int lc = 3, int lp = 0, size_t slice_len = 65536) {
    if (!data || len == 0) return 0;
    const size_t SL = slice_len;
    ByteVec sample;
    const uint8_t* s_ptr = data;
    size_t s_len = len;
    if (len > SL * 3) {
        sample.resize(SL * 3);
        const size_t offs[3] = { len * 15 / 100, len * 50 / 100, len * 85 / 100 };
        for (int s = 0; s < 3; ++s) {
            size_t so = std::min(offs[s], len - SL);
            std::memcpy(sample.data() + s * SL, data + so, SL);
        }
        s_ptr = sample.data();
        s_len = sample.size();
    }
    if (use_bsc) {
        codecs::bsc_init_once();
        ByteVec out(s_len + LIBBSC_HEADER_SIZE + 64);
        int res = bsc_compress(s_ptr, out.data(), static_cast<int>(s_len),
                               15, 72, LIBBSC_BLOCKSORTER_ST4, LIBBSC_CODER_QLFC_FAST, LIBBSC_FEATURE_FASTMODE);
        return (res > 0) ? static_cast<size_t>(res) : s_len;
    } else {
        CLzmaEncProps props;
        LzmaEncProps_Init(&props);
        props.level = 1;
        props.dictSize = std::min<uint32_t>(256U * 1024U, std::max<uint32_t>(4096U, static_cast<uint32_t>(s_len)));
        props.fb = 32;
        props.btMode = 0;
        props.numHashBytes = 4;
        props.mc = 8;
        props.lc = lc;
        props.lp = lp;
        props.writeEndMark = 0;
        props.numThreads = 1;
        SizeT dl = s_len + 128;
        ByteVec out(dl);
        Byte pe[5];
        SizeT ps = 5;
        if (LzmaEncode(out.data(), &dl, s_ptr, s_len, &props, pe, &ps, 0, nullptr, &g_Alloc, &g_Alloc) == SZ_OK) {
            return static_cast<size_t>(dl);
        }
        return s_len;
    }
}

inline bool probe_prefers_transform_with_raw(size_t raw_len, size_t raw_c, const uint8_t* tr, size_t tr_len, bool use_bsc, size_t* out_tr_c = nullptr) {
    if (raw_len == 0 || tr_len == 0) return false;
    if (tr_len > raw_len * 2ULL) return false;
    size_t tr_c = fast_probe_comp_size(tr, tr_len, use_bsc);
    if (out_tr_c) *out_tr_c = tr_c;
    size_t raw_sample_len = std::min<size_t>(raw_len, 196608ULL);
    size_t tr_sample_len = std::min<size_t>(tr_len, 196608ULL);
    double raw_est = (static_cast<double>(raw_c) / static_cast<double>(raw_sample_len)) * static_cast<double>(raw_len);
    double tr_est = (static_cast<double>(tr_c) / static_cast<double>(tr_sample_len)) * static_cast<double>(tr_len);
    return tr_est < raw_est * 0.985;
}

inline bool probe_prefers_transform(const uint8_t* raw, size_t raw_len, const uint8_t* tr, size_t tr_len, bool use_bsc) {
    if (raw_len == 0 || tr_len == 0) return false;
    if (tr_len > raw_len * 2ULL) return false;
    size_t raw_c = fast_probe_comp_size(raw, raw_len, use_bsc);
    return probe_prefers_transform_with_raw(raw_len, raw_c, tr, tr_len, use_bsc);
}

// ============================================================================
// 1. WAV Adaptive LPC + Mid-Side Stereo + Byte-Plane Split
// ============================================================================
inline SfpResult encode_wav_lpc(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 64 || std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0) return res;
    size_t pos = 12;
    uint16_t audio_fmt = 0, channels = 0, bps = 0;
    bool got_fmt = false;
    size_t data_off = 0, data_sz = 0;
    while (pos + 8 <= len) {
        uint32_t csz = rd_le32(data + pos + 4);
        if (pos + 8 + static_cast<size_t>(csz) > len) break;
        if (std::memcmp(data + pos, "fmt ", 4) == 0 && csz >= 16) {
            audio_fmt = rd_le16(data + pos + 8);
            channels = rd_le16(data + pos + 10);
            bps = rd_le16(data + pos + 22);
            got_fmt = true;
        } else if (std::memcmp(data + pos, "data", 4) == 0) {
            data_off = pos + 8;
            data_sz = csz;
            break;
        }
        pos += 8 + static_cast<size_t>(csz) + (csz & 1u);
    }
    if (!got_fmt || audio_fmt != 1 || bps != 16 || (channels != 1 && channels != 2) || data_sz < 16384) return res;
    size_t raw_probe = fast_probe_comp_size(data, len, false);
    if (raw_probe < 2048) return res;
    size_t frame_bytes = static_cast<size_t>(channels) * 2;
    size_t n_frames = data_sz / frame_bytes;
    size_t pcm_bytes = n_frames * frame_bytes;
    size_t tail_off = data_off + pcm_bytes;
    size_t tail_len = len - tail_off;

    std::vector<int32_t> ch0(n_frames), ch1(channels == 2 ? n_frames : 0);
    const uint8_t* pcm = data + data_off;
    if (channels == 1) {
        for (size_t i = 0; i < n_frames; ++i) {
            ch0[i] = static_cast<int16_t>(rd_le16(pcm + i * 2));
        }
    } else {
        for (size_t i = 0; i < n_frames; ++i) {
            int32_t l = static_cast<int16_t>(rd_le16(pcm + i * 4));
            int32_t r = static_cast<int16_t>(rd_le16(pcm + i * 4 + 2));
            int32_t diff = l - r;
            int32_t mid = r + (diff >> 1);
            ch0[i] = mid;
            ch1[i] = diff;
        }
    }

    constexpr size_t BLK = 4096;
    size_t n_blks = (n_frames + BLK - 1) / BLK;
    std::vector<uint8_t> orders(n_blks * channels, 1);
    size_t tot_samples = n_frames * channels;
    ByteVec lo_plane(tot_samples), hi_plane(tot_samples);

    auto encode_channel = [&](const std::vector<int32_t>& s, int c_idx, size_t plane_off) {
        for (size_t bi = 0; bi < n_blks; ++bi) {
            size_t st = bi * BLK;
            size_t en = std::min(n_frames, st + BLK);
            uint64_t err_sum[4] = {0, 0, 0, 0};
            size_t i = st;
            const size_t i3 = std::min(en, size_t(3));
            for (; i < i3; ++i) {
                int32_t s1 = (i >= 1) ? s[i - 1] : 0;
                int32_t s2 = (i >= 2) ? s[i - 2] : s1;
                int32_t s3 = s2;
                int32_t r1 = s[i] - s1;
                int32_t r2 = s[i] - (2 * s1 - s2);
                int32_t r3 = s[i] - (3 * s1 - 3 * s2 + s3);
                err_sum[1] += static_cast<uint64_t>(r1 < 0 ? -r1 : r1);
                err_sum[2] += static_cast<uint64_t>(r2 < 0 ? -r2 : r2);
                err_sum[3] += static_cast<uint64_t>(r3 < 0 ? -r3 : r3);
            }
            for (; i < en; ++i) {
                int32_t s1 = s[i - 1];
                int32_t s2 = s[i - 2];
                int32_t s3 = s[i - 3];
                int32_t r1 = s[i] - s1;
                int32_t r2 = s[i] - (2 * s1 - s2);
                int32_t r3 = s[i] - (3 * s1 - 3 * s2 + s3);
                err_sum[1] += static_cast<uint64_t>(r1 < 0 ? -r1 : r1);
                err_sum[2] += static_cast<uint64_t>(r2 < 0 ? -r2 : r2);
                err_sum[3] += static_cast<uint64_t>(r3 < 0 ? -r3 : r3);
            }
            uint8_t best_ord = 1;
            if (err_sum[2] < err_sum[best_ord]) best_ord = 2;
            if (err_sum[3] < err_sum[best_ord]) best_ord = 3;
            orders[bi * channels + c_idx] = best_ord;
            auto emit_sample = [&](size_t idx, int32_t pred) {
                int32_t r = s[idx] - pred;
                uint32_t zz = (static_cast<uint32_t>(r) << 1) ^ static_cast<uint32_t>(r >> 31);
                uint16_t u16 = static_cast<uint16_t>(zz);
                lo_plane[plane_off + idx] = static_cast<uint8_t>(u16 & 0xFF);
                hi_plane[plane_off + idx] = static_cast<uint8_t>((u16 >> 8) & 0xFF);
            };
            i = st;
            for (; i < i3; ++i) {
                int32_t s1 = (i >= 1) ? s[i - 1] : 0;
                int32_t s2 = (i >= 2) ? s[i - 2] : s1;
                int32_t s3 = s2;
                int32_t pred = (best_ord == 1) ? s1 : ((best_ord == 2) ? (2 * s1 - s2) : (3 * s1 - 3 * s2 + s3));
                emit_sample(i, pred);
            }
            switch (best_ord) {
                case 1:
                    for (; i < en; ++i) emit_sample(i, s[i - 1]);
                    break;
                case 2:
                    for (; i < en; ++i) emit_sample(i, 2 * s[i - 1] - s[i - 2]);
                    break;
                default:
                    for (; i < en; ++i) emit_sample(i, 3 * s[i - 1] - 3 * s[i - 2] + s[i - 3]);
                    break;
            }
        }
    };
    encode_channel(ch0, 0, 0);
    if (channels == 2) encode_channel(ch1, 1, n_frames);

    ByteVec tr;
    tr.reserve(32 + data_off + orders.size() + tot_samples * 2 + tail_len);
    tr.push_back(static_cast<uint8_t>(channels));
    wr_le32(tr, static_cast<uint32_t>(data_off));
    wr_le64(tr, static_cast<uint64_t>(n_frames));
    wr_le32(tr, static_cast<uint32_t>(tail_len));
    tr.insert(tr.end(), data, data + data_off);
    tr.insert(tr.end(), orders.begin(), orders.end());
    tr.insert(tr.end(), lo_plane.begin(), lo_plane.end());
    tr.insert(tr.end(), hi_plane.begin(), hi_plane.end());
    if (tail_len > 0) tr.insert(tr.end(), data + tail_off, data + len);

    size_t lpc_c = 0;
    if (!probe_prefers_transform_with_raw(len, raw_probe, tr.data(), tr.size(), false, &lpc_c)) return res;
    auto delta_res = precond::pcm16_delta_encode(data, len);
    if (delta_res.applied) {
        size_t dlt_c = fast_probe_comp_size(delta_res.data.data(), delta_res.data.size(), false);
        if (lpc_c >= dlt_c * 985 / 1000) return res;
    }
    res.applied = true;
    res.fmt_id = FMT_WAV_LPC;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline bool decode_wav_lpc(const uint8_t* src, size_t len, ByteVec& out) {
    if (len < 17) return false;
    uint8_t channels = src[0];
    if (channels != 1 && channels != 2) return false;
    uint32_t data_off = rd_le32(src + 1);
    uint64_t n_frames = rd_le64(src + 5);
    uint32_t tail_len = rd_le32(src + 13);
    constexpr size_t BLK = 4096;
    if (n_frames > (len / (2 * channels))) return false;
    size_t n_blks = (static_cast<size_t>(n_frames) + BLK - 1) / BLK;
    size_t ord_sz = n_blks * channels;
    size_t tot_samples = static_cast<size_t>(n_frames) * channels;
    size_t rem = len - 17;
    if (data_off > rem) return false;
    rem -= data_off;
    if (ord_sz > rem) return false;
    rem -= ord_sz;
    if (tot_samples > rem / 2) return false;
    rem -= tot_samples * 2;
    if (tail_len != rem) return false;

    const uint8_t* hdr = src + 17;
    const uint8_t* orders = hdr + data_off;
    const uint8_t* lo_plane = orders + ord_sz;
    const uint8_t* hi_plane = lo_plane + tot_samples;
    const uint8_t* tail = hi_plane + tot_samples;

    std::vector<int32_t> ch0(n_frames), ch1(channels == 2 ? n_frames : 0);
    auto decode_channel = [&](std::vector<int32_t>& s, int c_idx, size_t plane_off) {
        for (size_t bi = 0; bi < n_blks; ++bi) {
            size_t st = bi * BLK;
            size_t en = std::min<size_t>(n_frames, st + BLK);
            uint8_t ord = orders[bi * channels + c_idx];
            auto load_res = [&](size_t idx) -> int32_t {
                uint16_t u16 = static_cast<uint16_t>(lo_plane[plane_off + idx]) |
                               (static_cast<uint16_t>(hi_plane[plane_off + idx]) << 8);
                return static_cast<int32_t>(static_cast<int16_t>((u16 >> 1) ^ (~(u16 & 1u) + 1u)));
            };
            size_t i = st;
            const size_t i3 = std::min(en, size_t(3));
            for (; i < i3; ++i) {
                int32_t s1 = (i >= 1) ? s[i - 1] : 0;
                int32_t s2 = (i >= 2) ? s[i - 2] : s1;
                int32_t s3 = s2;
                int32_t pred = (ord == 1) ? s1 : ((ord == 2) ? (2 * s1 - s2) : (3 * s1 - 3 * s2 + s3));
                s[i] = pred + load_res(i);
            }
            switch (ord) {
                case 1:
                    for (; i < en; ++i) s[i] = s[i - 1] + load_res(i);
                    break;
                case 2:
                    for (; i < en; ++i) s[i] = (2 * s[i - 1] - s[i - 2]) + load_res(i);
                    break;
                default:
                    for (; i < en; ++i) s[i] = (3 * s[i - 1] - 3 * s[i - 2] + s[i - 3]) + load_res(i);
                    break;
            }
        }
    };
    decode_channel(ch0, 0, 0);
    if (channels == 2) decode_channel(ch1, 1, n_frames);

    size_t pcm_bytes = tot_samples * 2;
    out.resize(data_off + pcm_bytes + tail_len);
    std::memcpy(out.data(), hdr, data_off);
    uint8_t* pcm = out.data() + data_off;
    if (channels == 1) {
        for (size_t i = 0; i < n_frames; ++i) {
            int16_t v = static_cast<int16_t>(ch0[i]);
            std::memcpy(pcm + i * 2, &v, 2);
        }
    } else {
        for (size_t i = 0; i < n_frames; ++i) {
            int32_t mid = ch0[i];
            int32_t diff = ch1[i];
            int16_t r = static_cast<int16_t>(mid - (diff >> 1));
            int16_t l = static_cast<int16_t>(static_cast<int32_t>(r) + diff);
            std::memcpy(pcm + i * 4, &l, 2);
            std::memcpy(pcm + i * 4 + 2, &r, 2);
        }
    }
    if (tail_len > 0) std::memcpy(out.data() + data_off + pcm_bytes, tail, tail_len);
    return true;
}

// ============================================================================
// 2. CSV / TSV Columnar Separation
// ============================================================================
inline SfpResult encode_csv_col(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 8192) return res;
    size_t sample_len = std::min<size_t>(len, 16384);
    size_t printable = 0;
    for (size_t i = 0; i < sample_len; ++i) {
        uint8_t c = data[i];
        if ((c >= 32 && c <= 126) || c == '\n' || c == '\r' || c == '\t') ++printable;
    }
    if (printable * 100 < sample_len * 85) return res;

    // Pick delimiter from first 8 KB in a single pass
    const char delims[3] = {',', '\t', ';'};
    size_t nl_cnt = 0;
    size_t d_cnt[3] = {0, 0, 0}, first_cols[3] = {0, 0, 0}, match_lines[3] = {0, 0, 0}, cols[3] = {1, 1, 1};
    bool in_q = false;
    const size_t d_lim = std::min<size_t>(len, 8192);
    for (size_t i = 0; i < d_lim; ++i) {
        uint8_t c = data[i];
        if (c == '"') in_q = !in_q;
        else if (!in_q) {
            if (c == ',') { ++cols[0]; ++d_cnt[0]; }
            else if (c == '\t') { ++cols[1]; ++d_cnt[1]; }
            else if (c == ';') { ++cols[2]; ++d_cnt[2]; }
            else if (c == '\n') {
                ++nl_cnt;
                for (int k = 0; k < 3; ++k) {
                    if (nl_cnt == 1) first_cols[k] = cols[k];
                    if (cols[k] == first_cols[k]) ++match_lines[k];
                    cols[k] = 1;
                }
            }
        }
    }
    char best_delim = 0;
    size_t best_cols = 0;
    for (int k = 0; k < 3; ++k) {
        if (nl_cnt >= 8 && first_cols[k] >= 2 && first_cols[k] <= 256 &&
            match_lines[k] * 10 >= nl_cnt * 9 && d_cnt[k] >= nl_cnt) {
            if (first_cols[k] > best_cols) { best_cols = first_cols[k]; best_delim = delims[k]; }
        }
    }
    if (best_delim == 0) return res;

    // Parse all lines
    struct Row { size_t off; size_t len; uint8_t eol; }; // eol: 0=none, 1=\n, 2=\r\n
    std::vector<std::vector<std::pair<size_t, size_t>>> cols_data(best_cols);
    std::vector<uint8_t> row_eols;
    std::vector<std::pair<size_t, size_t>> fallback_lines; // lines with != best_cols
    std::vector<uint32_t> fallback_idx;

    size_t pos = 0;
    size_t row_idx = 0;
    std::vector<std::pair<size_t, size_t>> fields;
    fields.reserve(best_cols);
    while (pos < len) {
        size_t line_start = pos;
        bool in_q = false;
        fields.clear();
        size_t f_start = pos;
        while (pos < len) {
            uint8_t c = data[pos];
            if (c == '"') {
                in_q = !in_q;
                ++pos;
            } else if (c == static_cast<uint8_t>(best_delim) && !in_q) {
                fields.emplace_back(f_start, pos - f_start);
                ++pos;
                f_start = pos;
            } else if (c == '\n' && !in_q) {
                break;
            } else {
                ++pos;
            }
        }
        uint8_t eol = 0;
        size_t line_end = pos;
        if (pos < len && data[pos] == '\n') {
            if (pos > line_start && data[pos - 1] == '\r') {
                eol = 2;
                line_end = pos - 1;
            } else {
                eol = 1;
            }
            ++pos;
        }
        fields.emplace_back(f_start, line_end - f_start);
        if (fields.size() == best_cols) {
            row_eols.push_back(eol);
            for (size_t ci = 0; ci < best_cols; ++ci) {
                cols_data[ci].push_back(fields[ci]);
            }
        } else {
            // Too many irregular rows -> abort CSV transform
            if (fallback_idx.size() * 10 > row_idx + 10) return res;
            row_eols.push_back(eol | 0x80u);
            fallback_idx.push_back(static_cast<uint32_t>(row_idx));
            fallback_lines.emplace_back(line_start, line_end - line_start);
        }
        ++row_idx;
    }
    if (row_idx < 32) return res;

    ByteVec tr;
    tr.reserve(len + 64 + row_eols.size());
    tr.push_back(static_cast<uint8_t>(best_delim));
    wr_le32(tr, static_cast<uint32_t>(best_cols));
    wr_le32(tr, static_cast<uint32_t>(row_eols.size()));
    wr_le32(tr, static_cast<uint32_t>(fallback_lines.size()));
    tr.insert(tr.end(), row_eols.begin(), row_eols.end());
    for (size_t fi = 0; fi < fallback_lines.size(); ++fi) {
        wr_le32(tr, static_cast<uint32_t>(fallback_lines[fi].second));
        tr.insert(tr.end(), data + fallback_lines[fi].first, data + fallback_lines[fi].first + fallback_lines[fi].second);
    }
    for (size_t ci = 0; ci < best_cols; ++ci) {
        for (const auto& fp : cols_data[ci]) {
            tr.insert(tr.end(), data + fp.first, data + fp.first + fp.second);
            tr.push_back('\n');
        }
    }

    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), true)) return res;
    res.applied = true;
    res.fmt_id = FMT_CSV_COL;
    res.inner_codec = 0;
    res.data = std::move(tr);
    return res;
}

inline bool decode_csv_col(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len < 13) return false;
    char delim = static_cast<char>(src[0]);
    uint32_t n_cols = rd_le32(src + 1);
    uint32_t n_rows = rd_le32(src + 5);
    uint32_t n_fb = rd_le32(src + 9);
    size_t pos = 13;
    if (pos + n_rows > len || n_cols == 0 || n_fb > n_rows) return false;
    const uint8_t* row_eols = src + pos;
    pos += n_rows;

    if (n_fb > (len - pos) / 4) return false;
    std::vector<std::pair<size_t, size_t>> fb_spans(n_fb);
    for (uint32_t i = 0; i < n_fb; ++i) {
        if (pos + 4 > len) return false;
        uint32_t fl = rd_le32(src + pos);
        pos += 4;
        if (fl > len - pos) return false;
        fb_spans[i] = {pos, fl};
        pos += fl;
    }

    uint32_t n_reg = n_rows - n_fb;
    if (n_reg > 0 && n_cols > (len - pos) / n_reg) return false;
    std::vector<std::vector<std::pair<size_t, size_t>>> cols(n_cols);
    for (uint32_t ci = 0; ci < n_cols; ++ci) {
        cols[ci].resize(n_reg);
        for (uint32_t ri = 0; ri < n_reg; ++ri) {
            const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(src + pos, '\n', len - pos));
            if (!nl) return false;
            size_t fl = static_cast<size_t>(nl - (src + pos));
            cols[ci][ri] = {pos, fl};
            pos += fl + 1;
        }
    }

    out.resize(static_cast<size_t>(expected_orig));
    uint8_t* wp = out.data();
    size_t rem = out.size();
    uint32_t reg_i = 0, fb_i = 0;
    for (uint32_t ri = 0; ri < n_rows; ++ri) {
        uint8_t ef = row_eols[ri];
        uint8_t eol = ef & 0x7Fu;
        if (ef & 0x80u) {
            if (fb_i >= n_fb) return false;
            const auto& sp = fb_spans[fb_i++];
            if (sp.second > rem) return false;
            if (sp.second > 0) { std::memcpy(wp, src + sp.first, sp.second); wp += sp.second; rem -= sp.second; }
        } else {
            if (reg_i >= n_reg) return false;
            for (uint32_t ci = 0; ci < n_cols; ++ci) {
                if (ci > 0) {
                    if (rem == 0) return false;
                    *wp++ = static_cast<uint8_t>(delim);
                    --rem;
                }
                const auto& sp = cols[ci][reg_i];
                if (sp.second > rem) return false;
                if (sp.second > 0) { std::memcpy(wp, src + sp.first, sp.second); wp += sp.second; rem -= sp.second; }
            }
            ++reg_i;
        }
        if (eol == 2) {
            if (rem < 2) return false;
            *wp++ = '\r'; *wp++ = '\n'; rem -= 2;
        } else if (eol == 1) {
            if (rem < 1) return false;
            *wp++ = '\n'; --rem;
        }
    }
    return rem == 0;
}

// ============================================================================
// 3. FASTQ 4-Stream Split + 2-bit DNA Packing + Header Prefix-Delta
// ============================================================================
inline SfpResult encode_fastq(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 4096 || data[0] != '@') return res;

    ByteVec h_stream, s_packed, s_exc, p_stream, q_stream, eols;
    std::vector<uint32_t> s_lens;
    size_t pos = 0;
    auto read_line = [&](size_t& off, size_t& l_len, uint8_t& eol) -> bool {
        if (pos >= len) return false;
        off = pos;
        const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(data + pos, '\n', len - pos));
        if (nl) {
            size_t end = static_cast<size_t>(nl - data);
            if (end > off && data[end - 1] == '\r') { eol = 2; l_len = end - 1 - off; }
            else { eol = 1; l_len = end - off; }
            pos = end + 1;
        } else {
            eol = 0;
            l_len = len - off;
            pos = len;
        }
        return true;
    };

    uint32_t n_rec = 0;
    std::vector<uint8_t> prev_hdr;
    uint64_t total_bases = 0;
    uint8_t cur_byte = 0;
    int bit_pos = 0;
    uint64_t last_exc_pos = 0;
    auto write_varint = [](ByteVec& dst, uint64_t v) {
        while (v >= 0x80) {
            dst.push_back(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
            v >>= 7;
        }
        dst.push_back(static_cast<uint8_t>(v));
    };

    while (pos < len) {
        size_t o1, l1, o2, l2, o3, l3, o4, l4;
        uint8_t e1, e2, e3, e4;
        if (!read_line(o1, l1, e1) || l1 == 0 || data[o1] != '@') return res;
        if (!read_line(o2, l2, e2) || l2 == 0) return res;
        if (!read_line(o3, l3, e3) || l3 == 0 || data[o3] != '+') return res;
        if (!read_line(o4, l4, e4) || l4 != l2) return res;
        eols.push_back(e1 | (e2 << 2) | (e3 << 4) | (e4 << 6));

        // Header prefix-delta coding
        size_t common = 0;
        size_t max_c = std::min(prev_hdr.size(), std::min<size_t>(l1, 65535));
        while (common < max_c && prev_hdr[common] == data[o1 + common]) ++common;
        wr_le16(h_stream, static_cast<uint16_t>(common));
        wr_le16(h_stream, static_cast<uint16_t>(l1 - common));
        h_stream.insert(h_stream.end(), data + o1 + common, data + o1 + l1);
        prev_hdr.assign(data + o1, data + o1 + l1);

        // 2-bit DNA base packing
        s_lens.push_back(static_cast<uint32_t>(l2));
        for (size_t i = 0; i < l2; ++i) {
            uint8_t c = data[o2 + i];
            uint8_t code = 0;
            bool is_acgt = true;
            switch (c) {
                case 'A': code = 0; break;
                case 'C': code = 1; break;
                case 'G': code = 2; break;
                case 'T': code = 3; break;
                default:  code = 0; is_acgt = false; break;
            }
            if (!is_acgt) {
                write_varint(s_exc, total_bases - last_exc_pos);
                s_exc.push_back(c);
                last_exc_pos = total_bases;
            }
            cur_byte |= static_cast<uint8_t>(code << bit_pos);
            bit_pos += 2;
            if (bit_pos == 8) {
                s_packed.push_back(cur_byte);
                cur_byte = 0;
                bit_pos = 0;
            }
            ++total_bases;
        }

        p_stream.insert(p_stream.end(), data + o3, data + o3 + l3);
        p_stream.push_back('\n');
        q_stream.insert(q_stream.end(), data + o4, data + o4 + l4);
        q_stream.push_back('\n');
        ++n_rec;
    }
    if (bit_pos > 0) s_packed.push_back(cur_byte);
    if (n_rec < 16) return res;

    ByteVec tr;
    tr.reserve(32 + n_rec * 5 + h_stream.size() + s_packed.size() + s_exc.size() + p_stream.size() + q_stream.size());
    wr_le32(tr, n_rec);
    wr_le32(tr, static_cast<uint32_t>(h_stream.size()));
    wr_le32(tr, static_cast<uint32_t>(s_packed.size()));
    wr_le32(tr, static_cast<uint32_t>(s_exc.size()));
    wr_le32(tr, static_cast<uint32_t>(p_stream.size()));
    wr_le32(tr, static_cast<uint32_t>(q_stream.size()));
    tr.insert(tr.end(), eols.begin(), eols.end());
    for (uint32_t sl : s_lens) wr_le32(tr, sl);
    tr.insert(tr.end(), h_stream.begin(), h_stream.end());
    tr.insert(tr.end(), s_packed.begin(), s_packed.end());
    tr.insert(tr.end(), s_exc.begin(), s_exc.end());
    tr.insert(tr.end(), p_stream.begin(), p_stream.end());
    tr.insert(tr.end(), q_stream.begin(), q_stream.end());

    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), true)) return res;
    res.applied = true;
    res.fmt_id = FMT_FASTQ;
    res.inner_codec = 0;
    res.data = std::move(tr);
    return res;
}

inline bool decode_fastq(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len < 24) return false;
    uint32_t n_rec = rd_le32(src);
    uint32_t hs = rd_le32(src + 4), sp_sz = rd_le32(src + 8), se_sz = rd_le32(src + 12);
    uint32_t ps = rd_le32(src + 16), qs = rd_le32(src + 20);
    size_t pos = 24;
    if (pos + n_rec * 5ULL + hs + sp_sz + se_sz + ps + qs != len) return false;
    const uint8_t* eols = src + pos; pos += n_rec;
    const uint8_t* sl_ptr = src + pos; pos += n_rec * 4ULL;
    const uint8_t* hp = src + pos; pos += hs;
    const uint8_t* sp = src + pos; pos += sp_sz;
    const uint8_t* sep = src + pos; pos += se_sz;
    const uint8_t* pp = src + pos; pos += ps;
    const uint8_t* qp = src + pos;

    // Decode exceptions into flat map
    size_t se_off = 0;
    uint64_t next_exc_pos = UINT64_MAX;
    uint8_t next_exc_ch = 0;
    auto read_next_exc = [&](uint64_t base_acc) -> bool {
        if (se_off >= se_sz) { next_exc_pos = UINT64_MAX; return true; }
        uint64_t delta = 0;
        int shift = 0;
        while (se_off < se_sz) {
            uint8_t b = sep[se_off++];
            delta |= static_cast<uint64_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) break;
            shift += 7;
        }
        if (se_off >= se_sz) return false;
        next_exc_pos = base_acc + delta;
        next_exc_ch = sep[se_off++];
        return true;
    };
    if (!read_next_exc(0)) return false;

    out.resize(static_cast<size_t>(expected_orig));
    uint8_t* wp = out.data();
    size_t rem = out.size();
    size_t ho = 0, po = 0, qo = 0;
    uint64_t base_idx = 0;
    std::vector<uint8_t> prev_hdr;
    auto push_eol = [&](uint8_t eol) -> bool {
        if (eol == 2) { if (rem < 2) return false; *wp++ = '\r'; *wp++ = '\n'; rem -= 2; }
        else if (eol == 1) { if (rem < 1) return false; *wp++ = '\n'; --rem; }
        return true;
    };
    auto copy_next = [&](const uint8_t* base, size_t tot, size_t& off, uint8_t eol) -> bool {
        const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(base + off, '\n', tot - off));
        if (!nl) return false;
        size_t l = static_cast<size_t>(nl - (base + off));
        if (l > rem) return false;
        if (l > 0) { std::memcpy(wp, base + off, l); wp += l; rem -= l; }
        off += l + 1;
        return push_eol(eol);
    };
    static const char kBases[4] = {'A', 'C', 'G', 'T'};
    for (uint32_t i = 0; i < n_rec; ++i) {
        uint8_t e = eols[i];
        if (ho + 4 > hs) return false;
        uint16_t common = rd_le16(hp + ho);
        uint16_t suf = rd_le16(hp + ho + 2);
        ho += 4;
        if (common > prev_hdr.size() || ho + suf > hs) return false;
        prev_hdr.resize(static_cast<size_t>(common) + suf);
        if (suf > 0) std::memcpy(prev_hdr.data() + common, hp + ho, suf);
        ho += suf;
        const size_t hlen = prev_hdr.size();
        if (hlen > rem) return false;
        if (hlen > 0) { std::memcpy(wp, prev_hdr.data(), hlen); wp += hlen; rem -= hlen; }
        if (!push_eol(e & 3u)) return false;

        uint32_t slen = rd_le32(sl_ptr + i * 4ULL);
        if (slen > rem) return false;
        for (uint32_t j = 0; j < slen; ++j) {
            uint8_t ch;
            if (base_idx == next_exc_pos) {
                ch = next_exc_ch;
                if (!read_next_exc(next_exc_pos)) return false;
            } else {
                size_t byte_i = static_cast<size_t>(base_idx >> 2);
                if (byte_i >= sp_sz) return false;
                uint8_t code = (sp[byte_i] >> ((base_idx & 3u) * 2)) & 3u;
                ch = static_cast<uint8_t>(kBases[code]);
            }
            *wp++ = ch;
            ++base_idx;
        }
        rem -= slen;
        if (!push_eol((e >> 2) & 3u)) return false;

        if (!copy_next(pp, ps, po, (e >> 4) & 3u)) return false;
        if (!copy_next(qp, qs, qo, (e >> 6) & 3u)) return false;
    }
    return rem == 0;
}

// ============================================================================
// 4. IEEE-754 Float32 / Float64 Byte-Plane Transpose + XOR
// ============================================================================
inline SfpResult encode_float_bp(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 16384) return res;
    size_t hdr_len = 0;
    uint8_t elem_sz = 0;
    if (len >= 16 && std::memcmp(data, "\x93NUMPY", 6) == 0) {
        uint8_t maj = data[6];
        size_t hlen = (maj == 1) ? rd_le16(data + 8) : rd_le32(data + 8);
        size_t prefix = (maj == 1) ? 10 : 12;
        if (prefix + hlen <= len) {
            std::string hdr_str(reinterpret_cast<const char*>(data + prefix), hlen);
            if (hdr_str.find("'<f4'") != std::string::npos || hdr_str.find("\"<f4\"") != std::string::npos) elem_sz = 4;
            else if (hdr_str.find("'<f8'") != std::string::npos || hdr_str.find("\"<f8\"") != std::string::npos) elem_sz = 8;
            if (elem_sz != 0) hdr_len = prefix + hlen;
        }
    }
    if (elem_sz == 0) {
        size_t asc_n = std::min<size_t>(len, 4096);
        size_t asc_cnt = 0;
        for (size_t i = 0; i < asc_n; ++i) {
            uint8_t c = data[i];
            if ((c >= 32 && c <= 126) || c == '\n' || c == '\r' || c == '\t') ++asc_cnt;
        }
        if (asc_cnt * 100 >= asc_n * 75) return res;
        // Heuristic for raw f32 / f64 arrays: check exponent top-byte clustering
        for (uint8_t w : {uint8_t(8), uint8_t(4)}) {
            if ((len % w) != 0) continue;
            size_t n_check = std::min<size_t>(len / w, 4096);
            uint32_t top_cnt = 0;
            for (size_t i = 0; i < n_check; ++i) {
                uint8_t top = data[i * w + (w - 1)] & 0x7Fu;
                if (w == 4 ? (top >= 0x38 && top <= 0x48) : (top >= 0x3F && top <= 0x41)) ++top_cnt;
            }
            if (top_cnt * 100 >= n_check * 80) { elem_sz = w; break; }
        }
    }
    if (elem_sz == 0 || len <= hdr_len + 4096) return res;
    size_t pay_len = len - hdr_len;
    size_t n_elems = pay_len / elem_sz;
    size_t rem_tail = pay_len % elem_sz;
    const uint8_t* pay = data + hdr_len;

    auto build_mode = [&](uint8_t xor_mode) -> ByteVec {
        ByteVec out;
        out.resize(11 + hdr_len + pay_len);
        out[0] = elem_sz;
        out[1] = xor_mode;
        uint32_t hl32 = static_cast<uint32_t>(hdr_len);
        uint32_t tl32 = static_cast<uint32_t>(rem_tail);
        std::memcpy(out.data() + 2, &hl32, 4);
        std::memcpy(out.data() + 6, &tl32, 4);
        out[10] = 0;
        if (hdr_len > 0) std::memcpy(out.data() + 11, data, hdr_len);
        uint8_t* planes = out.data() + 11 + hdr_len;
        if (!prism::gpu::PrismGpu::instance().float_bp_enc(pay, planes, n_elems, elem_sz, xor_mode)) {
            if (xor_mode == 0) {
                for (size_t i = 0; i < n_elems; ++i) {
                    for (uint8_t b = 0; b < elem_sz; ++b) {
                        planes[static_cast<size_t>(b) * n_elems + i] = pay[i * elem_sz + b];
                    }
                }
            } else {
                uint64_t prev = 0;
                for (size_t i = 0; i < n_elems; ++i) {
                    uint64_t cur = 0;
                    std::memcpy(&cur, pay + i * elem_sz, elem_sz);
                    uint64_t x = cur ^ prev;
                    prev = cur;
                    for (uint8_t b = 0; b < elem_sz; ++b) {
                        planes[static_cast<size_t>(b) * n_elems + i] = static_cast<uint8_t>((x >> (b * 8)) & 0xFFu);
                    }
                }
            }
        }
        if (rem_tail > 0) std::memcpy(planes + n_elems * elem_sz, pay + n_elems * elem_sz, rem_tail);
        return out;
    };

    ByteVec m0 = build_mode(0);
    ByteVec m1 = build_mode(1);
    size_t c0 = fast_probe_comp_size(m0.data(), m0.size(), false, 0, 0);
    size_t c1 = fast_probe_comp_size(m1.data(), m1.size(), false, 0, 0);
    ByteVec& best = (c1 < c0) ? m1 : m0;
    size_t raw_c = fast_probe_comp_size(data, len, false);
    size_t best_c = std::min(c0, c1);
    if (best_c >= raw_c * 85 / 100) return res;
    res.applied = true;
    res.fmt_id = FMT_FLOAT_BP;
    res.inner_codec = 5;
    res.data = std::move(best);
    return res;
}

inline bool decode_float_bp(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len < 11) return false;
    uint8_t elem_sz = src[0];
    uint8_t xor_mode = src[1];
    uint32_t hdr_len = rd_le32(src + 2);
    uint32_t rem_tail = rd_le32(src + 6);
    if ((elem_sz != 4 && elem_sz != 8) || 11ULL + hdr_len + rem_tail > len) return false;
    size_t body_len = len - 11 - hdr_len - rem_tail;
    if ((body_len % elem_sz) != 0) return false;
    size_t n_elems = body_len / elem_sz;

    out.resize(hdr_len + body_len + rem_tail);
    if (hdr_len > 0) std::memcpy(out.data(), src + 11, hdr_len);
    const uint8_t* planes = src + 11 + hdr_len;
    uint8_t* dst = out.data() + hdr_len;
    if (prism::gpu::PrismGpu::instance().float_bp_dec(planes, dst, n_elems, elem_sz)) {
        if (xor_mode != 0) {
            uint64_t prev = 0;
            for (size_t i = 0; i < n_elems; ++i) {
                uint64_t x = 0;
                std::memcpy(&x, dst + i * elem_sz, elem_sz);
                uint64_t cur = prev ^ x;
                prev = cur;
                std::memcpy(dst + i * elem_sz, &cur, elem_sz);
            }
        }
    } else if (xor_mode == 0) {
        size_t i = 0;
#ifdef __SSE2__
        if (elem_sz == 4) {
            const uint8_t* p0 = planes;
            const uint8_t* p1 = planes + n_elems;
            const uint8_t* p2 = planes + n_elems * 2;
            const uint8_t* p3 = planes + n_elems * 3;
            for (; i + 16 <= n_elems; i += 16) {
                __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + i));
                __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + i));
                __m128i b2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + i));
                __m128i b3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p3 + i));
                __m128i lo01 = _mm_unpacklo_epi8(b0, b1);
                __m128i hi01 = _mm_unpackhi_epi8(b0, b1);
                __m128i lo23 = _mm_unpacklo_epi8(b2, b3);
                __m128i hi23 = _mm_unpackhi_epi8(b2, b3);
                uint8_t* d = dst + i * 4;
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 0),  _mm_unpacklo_epi16(lo01, lo23));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 16), _mm_unpackhi_epi16(lo01, lo23));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 32), _mm_unpacklo_epi16(hi01, hi23));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 48), _mm_unpackhi_epi16(hi01, hi23));
            }
        } else if (elem_sz == 8) {
            const uint8_t* p0 = planes;
            const uint8_t* p1 = planes + n_elems;
            const uint8_t* p2 = planes + n_elems * 2;
            const uint8_t* p3 = planes + n_elems * 3;
            const uint8_t* p4 = planes + n_elems * 4;
            const uint8_t* p5 = planes + n_elems * 5;
            const uint8_t* p6 = planes + n_elems * 6;
            const uint8_t* p7 = planes + n_elems * 7;
            for (; i + 16 <= n_elems; i += 16) {
                __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + i));
                __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + i));
                __m128i b2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + i));
                __m128i b3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p3 + i));
                __m128i b4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p4 + i));
                __m128i b5 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p5 + i));
                __m128i b6 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p6 + i));
                __m128i b7 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p7 + i));
                __m128i lo01 = _mm_unpacklo_epi8(b0, b1), hi01 = _mm_unpackhi_epi8(b0, b1);
                __m128i lo23 = _mm_unpacklo_epi8(b2, b3), hi23 = _mm_unpackhi_epi8(b2, b3);
                __m128i lo45 = _mm_unpacklo_epi8(b4, b5), hi45 = _mm_unpackhi_epi8(b4, b5);
                __m128i lo67 = _mm_unpacklo_epi8(b6, b7), hi67 = _mm_unpackhi_epi8(b6, b7);
                __m128i q0 = _mm_unpacklo_epi16(lo01, lo23), q1 = _mm_unpackhi_epi16(lo01, lo23);
                __m128i q2 = _mm_unpacklo_epi16(hi01, hi23), q3 = _mm_unpackhi_epi16(hi01, hi23);
                __m128i r0 = _mm_unpacklo_epi16(lo45, lo67), r1 = _mm_unpackhi_epi16(lo45, lo67);
                __m128i r2 = _mm_unpacklo_epi16(hi45, hi67), r3 = _mm_unpackhi_epi16(hi45, hi67);
                uint8_t* d = dst + i * 8;
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d +   0), _mm_unpacklo_epi32(q0, r0));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d +  16), _mm_unpackhi_epi32(q0, r0));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d +  32), _mm_unpacklo_epi32(q1, r1));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d +  48), _mm_unpackhi_epi32(q1, r1));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d +  64), _mm_unpacklo_epi32(q2, r2));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d +  80), _mm_unpackhi_epi32(q2, r2));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d +  96), _mm_unpacklo_epi32(q3, r3));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 112), _mm_unpackhi_epi32(q3, r3));
            }
        }
#endif
        for (; i < n_elems; ++i) {
            for (uint8_t b = 0; b < elem_sz; ++b) {
                dst[i * elem_sz + b] = planes[static_cast<size_t>(b) * n_elems + i];
            }
        }
    } else {
        uint64_t prev = 0;
        for (size_t i = 0; i < n_elems; ++i) {
            uint64_t x = 0;
            for (uint8_t b = 0; b < elem_sz; ++b) {
                x |= static_cast<uint64_t>(planes[static_cast<size_t>(b) * n_elems + i]) << (b * 8);
            }
            uint64_t cur = prev ^ x;
            prev = cur;
            std::memcpy(dst + i * elem_sz, &cur, elem_sz);
        }
    }
    if (rem_tail > 0) std::memcpy(dst + body_len, planes + body_len, rem_tail);
    return out.size() == expected_orig;
}

// ============================================================================
// 5. SQLite 3 Page-Type Grouping
// ============================================================================
inline SfpResult encode_sqlite(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 8192 || std::memcmp(data, "SQLite format 3\0", 16) != 0) return res;
    uint32_t raw_ps = rd_be16(data + 16);
    uint32_t ps = (raw_ps == 1) ? 65536u : raw_ps;
    if (ps < 512 || ps > 65536 || (ps & (ps - 1)) != 0 || (len % ps) != 0) return res;
    size_t n_pages = len / ps;
    if (n_pages < 4) return res;

    // Group pages by B-tree type (0x02, 0x05, 0x0A, 0x0D -> 0..3, other -> 4)
    auto map_ptype = [](uint8_t pt) -> uint8_t {
        if (pt == 0x0D) return 0;
        if (pt == 0x05) return 1;
        if (pt == 0x0A) return 2;
        if (pt == 0x02) return 3;
        return 4;
    };

    ByteVec ptypes(n_pages);
    std::vector<size_t> grp_counts(5, 0);
    for (size_t pi = 0; pi < n_pages; ++pi) {
        size_t hdr_off = (pi == 0) ? 100 : 0;
        uint8_t g = map_ptype(data[pi * ps + hdr_off]);
        ptypes[pi] = g;
        ++grp_counts[g];
    }

    ByteVec tr;
    tr.reserve(8 + n_pages + len);
    wr_le32(tr, ps);
    wr_le32(tr, static_cast<uint32_t>(n_pages));
    tr.insert(tr.end(), ptypes.begin(), ptypes.end());
    for (uint8_t g = 0; g < 5; ++g) {
        for (size_t pi = 0; pi < n_pages; ++pi) {
            if (ptypes[pi] == g) {
                tr.insert(tr.end(), data + pi * ps, data + (pi + 1) * ps);
            }
        }
    }

    size_t raw_probe = fast_probe_comp_size(data, len, false);
    if (raw_probe < 2048) return res;
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_SQLITE;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline bool decode_sqlite(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len < 8) return false;
    uint32_t ps = rd_le32(src);
    uint32_t n_pages = rd_le32(src + 4);
    if (ps < 512 || 8ULL + n_pages + static_cast<uint64_t>(n_pages) * ps != len) return false;
    const uint8_t* ptypes = src + 8;
    const uint8_t* pages = ptypes + n_pages;

    std::vector<size_t> grp_offs(5, 0);
    size_t cur = 0;
    for (uint8_t g = 0; g < 5; ++g) {
        grp_offs[g] = cur;
        for (uint32_t pi = 0; pi < n_pages; ++pi) {
            if (ptypes[pi] == g) cur += ps;
        }
    }
    out.resize(static_cast<size_t>(n_pages) * ps);
    for (uint32_t pi = 0; pi < n_pages; ++pi) {
        uint8_t g = ptypes[pi];
        if (g >= 5) return false;
        std::memcpy(out.data() + static_cast<size_t>(pi) * ps, pages + grp_offs[g], ps);
        grp_offs[g] += ps;
    }
    return out.size() == expected_orig;
}

// ============================================================================
// 6. PDF /FlateDecode Stream Unfiltering (exact re-deflate verified)
// ============================================================================
inline SfpResult encode_pdf_stream(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 4096 || std::memcmp(data, "%PDF-", 5) != 0) return res;

    struct PdfPatch {
        uint64_t data_off;
        uint32_t csize;
        uint32_t usize;
        uint8_t level;
        ByteVec raw_buf;
    };
    std::vector<PdfPatch> patches;
    size_t total_inflated = 0;
    constexpr size_t MAX_PDF_INFLATED = 256ULL * 1024 * 1024;
    size_t pos = 0;
    while (pos + 16 < len) {
        const uint8_t* hit = static_cast<const uint8_t*>(std::memchr(data + pos, 's', len - pos));
        if (!hit) break;
        size_t s_pos = static_cast<size_t>(hit - data);
        if (s_pos + 10 < len && std::memcmp(data + s_pos, "stream", 6) == 0 &&
            (data[s_pos + 6] == '\n' || (data[s_pos + 6] == '\r' && data[s_pos + 7] == '\n'))) {
            size_t dict_start = (s_pos > 512) ? (s_pos - 512) : 0;
            std::string dict_win(reinterpret_cast<const char*>(data + dict_start), s_pos - dict_start);
            bool is_flate = (dict_win.find("/FlateDecode") != std::string::npos);
            bool has_other = (dict_win.find("/DCTDecode") != std::string::npos ||
                              dict_win.find("/JPXDecode") != std::string::npos ||
                              dict_win.find("/JBIG2Decode") != std::string::npos ||
                              dict_win.find("/Crypt") != std::string::npos ||
                              dict_win.find("/ASCII85Decode") != std::string::npos ||
                              dict_win.find("/ASCIIHexDecode") != std::string::npos);
            size_t zoff = s_pos + ((data[s_pos + 6] == '\r') ? 8 : 7);
            if (is_flate && !has_other && zoff + 12 < len && data[zoff] == 0x78) {
                z_stream zs{};
                if (inflateInit2(&zs, 15) == Z_OK) {
                    ByteVec tmp;
                    zs.next_in = const_cast<Bytef*>(data + zoff);
                    zs.avail_in = static_cast<uInt>(std::min<size_t>(len - zoff, 16ULL * 1024 * 1024));
                    int ret = Z_OK;
                    while (ret == Z_OK && tmp.size() < 16ULL * 1024 * 1024) {
                        size_t old_sz = tmp.size();
                        tmp.resize(old_sz + 65536);
                        zs.next_out = tmp.data() + old_sz;
                        zs.avail_out = 65536;
                        ret = inflate(&zs, Z_NO_FLUSH);
                        tmp.resize(old_sz + (65536 - zs.avail_out));
                    }
                    uint32_t csz = static_cast<uint32_t>(zs.total_in);
                    inflateEnd(&zs);
                    if (ret == Z_STREAM_END && csz >= 16 && tmp.size() > csz && total_inflated + tmp.size() <= MAX_PDF_INFLATED) {
                        static constexpr int kLvls[5] = {6, 9, 8, 5, 1};
                        ByteVec redef(tmp.size() + 1024);
                        bool matched = false;
                        uint8_t matched_lvl = 0;
                        for (int lvl : kLvls) {
                            z_stream ds{};
                            if (deflateInit2(&ds, lvl, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
                                ds.next_in = tmp.data();
                                ds.avail_in = static_cast<uInt>(tmp.size());
                                ds.next_out = redef.data();
                                ds.avail_out = static_cast<uInt>(redef.size());
                                int dr = deflate(&ds, Z_FINISH);
                                uInt rlen = ds.total_out;
                                deflateEnd(&ds);
                                if (dr == Z_STREAM_END && rlen == csz && std::memcmp(redef.data(), data + zoff, csz) == 0) {
                                    matched = true;
                                    matched_lvl = static_cast<uint8_t>(lvl);
                                    break;
                                }
                            }
                        }
                        if (matched) {
                            total_inflated += tmp.size();
                            patches.push_back(PdfPatch{static_cast<uint64_t>(zoff), csz, static_cast<uint32_t>(tmp.size()), matched_lvl, std::move(tmp)});
                            pos = zoff + csz;
                            continue;
                        }
                    }
                }
            }
        }
        pos = s_pos + 1;
    }
    if (patches.empty()) return res;

    ByteVec tr;
    tr.reserve(4 + patches.size() * 17 + len + total_inflated);
    wr_le32(tr, static_cast<uint32_t>(patches.size()));
    for (const auto& p : patches) {
        wr_le64(tr, p.data_off);
        wr_le32(tr, p.csize);
        wr_le32(tr, p.usize);
        tr.push_back(p.level);
    }
    size_t cur = 0;
    for (auto& p : patches) {
        tr.insert(tr.end(), data + cur, data + p.data_off);
        tr.insert(tr.end(), p.raw_buf.begin(), p.raw_buf.end());
        ByteVec().swap(p.raw_buf);
        cur = static_cast<size_t>(p.data_off) + p.csize;
    }
    tr.insert(tr.end(), data + cur, data + len);

    size_t raw_probe = fast_probe_comp_size(data, len, true);
    if (raw_probe < 1024) return res;
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), true)) return res;
    res.applied = true;
    res.fmt_id = FMT_PDF_STREAM;
    res.inner_codec = 0;
    res.data = std::move(tr);
    return res;
}

inline bool decode_pdf_stream(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len < 4) return false;
    uint32_t np = rd_le32(src);
    size_t pos = 4;
    if (pos + static_cast<size_t>(np) * 17 > len) return false;
    struct PInfo { uint64_t off; uint32_t csize; uint32_t usize; uint8_t lvl; };
    std::vector<PInfo> ps(np);
    for (uint32_t i = 0; i < np; ++i) {
        ps[i].off = rd_le64(src + pos);
        ps[i].csize = rd_le32(src + pos + 8);
        ps[i].usize = rd_le32(src + pos + 12);
        ps[i].lvl = src[pos + 16];
        pos += 17;
    }
    const uint8_t* tr = src + pos;
    size_t tr_len = len - pos;

    out.clear();
    out.reserve(static_cast<size_t>(expected_orig));
    size_t tr_cur = 0;
    for (uint32_t i = 0; i < np; ++i) {
        size_t gap = static_cast<size_t>(ps[i].off) - out.size();
        if (tr_cur + gap + ps[i].usize > tr_len) return false;
        out.insert(out.end(), tr + tr_cur, tr + tr_cur + gap);
        tr_cur += gap;

        ByteVec redef(ps[i].csize + 1024);
        z_stream ds{};
        if (deflateInit2(&ds, ps[i].lvl, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        ds.next_in = const_cast<Bytef*>(tr + tr_cur);
        ds.avail_in = ps[i].usize;
        ds.next_out = redef.data();
        ds.avail_out = static_cast<uInt>(redef.size());
        int dr = deflate(&ds, Z_FINISH);
        uInt rlen = ds.total_out;
        deflateEnd(&ds);
        if (dr != Z_STREAM_END || rlen != ps[i].csize) return false;
        out.insert(out.end(), redef.data(), redef.data() + rlen);
        tr_cur += ps[i].usize;
    }
    if (tr_cur <= tr_len) out.insert(out.end(), tr + tr_cur, tr + tr_len);
    return out.size() == expected_orig;
}

// ============================================================================
// 7. Apache Parquet GZIP-page Unfilter
// ============================================================================
inline SfpResult encode_parquet(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 16384 || std::memcmp(data, "PAR1", 4) != 0 || std::memcmp(data + len - 4, "PAR1", 4) != 0) return res;
    auto z_res = precond::zip_precomp_encode(data, len, false);
    if (!z_res.applied) return res;

    ByteVec tr;
    tr.reserve(8 + z_res.patch_meta.size() + z_res.transformed.size());
    wr_le32(tr, static_cast<uint32_t>(z_res.patch_meta.size()));
    tr.insert(tr.end(), z_res.patch_meta.begin(), z_res.patch_meta.end());
    tr.insert(tr.end(), z_res.transformed.begin(), z_res.transformed.end());

    size_t raw_probe = fast_probe_comp_size(data, len, false);
    if (raw_probe < 2048) return res;
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PARQUET;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline bool decode_parquet(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len < 4) return false;
    uint32_t pm_sz = rd_le32(src);
    if (4ULL + pm_sz > len) return false;
    return precond::zip_precomp_decode(src + 4 + pm_sz, len - 4 - pm_sz, src + 4, pm_sz, expected_orig, out);
}

// ============================================================================
// 8. Git Packfile / Loose Zlib Object Unfiltering
// ============================================================================
inline SfpResult encode_git_obj(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 64) return res;
    bool is_pack = (len >= 32 && std::memcmp(data, "PACK\x00\x00\x00", 7) == 0 && (data[7] == 2 || data[7] == 3));
    bool is_loose = (!is_pack && data[0] == 0x78 && (data[1] == 0x01 || data[1] == 0x9C || data[1] == 0xDA));
    if (!is_pack && !is_loose) return res;

    struct GitPatch { uint64_t off; uint32_t csize; uint32_t usize; uint8_t lvl; ByteVec raw; };
    std::vector<GitPatch> patches;
    size_t total_inf = 0;

    auto try_zlib_at = [&](size_t zoff) -> size_t {
        if (zoff + 8 >= len || data[zoff] != 0x78) return 0;
        z_stream zs{};
        if (inflateInit2(&zs, 15) != Z_OK) return 0;
        ByteVec tmp;
        zs.next_in = const_cast<Bytef*>(data + zoff);
        zs.avail_in = static_cast<uInt>(std::min<size_t>(len - zoff, 16ULL * 1024 * 1024));
        int ret = Z_OK;
        while (ret == Z_OK && tmp.size() < 16ULL * 1024 * 1024) {
            size_t old_sz = tmp.size();
            tmp.resize(old_sz + 65536);
            zs.next_out = tmp.data() + old_sz;
            zs.avail_out = 65536;
            ret = inflate(&zs, Z_NO_FLUSH);
            tmp.resize(old_sz + (65536 - zs.avail_out));
        }
        uint32_t csz = static_cast<uint32_t>(zs.total_in);
        inflateEnd(&zs);
        if (ret != Z_STREAM_END || csz < 8 || tmp.size() <= csz) return 0;
        if (is_loose && !(tmp.size() >= 6 && (std::memcmp(tmp.data(), "blob ", 5) == 0 ||
            std::memcmp(tmp.data(), "tree ", 5) == 0 || std::memcmp(tmp.data(), "commit ", 7) == 0 ||
            std::memcmp(tmp.data(), "tag ", 4) == 0))) {
            return 0;
        }
        static constexpr int kLvls[5] = {1, 6, 9, 5, 8};
        ByteVec redef(tmp.size() + 1024);
        for (int lvl : kLvls) {
            z_stream ds{};
            if (deflateInit2(&ds, lvl, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
                ds.next_in = tmp.data();
                ds.avail_in = static_cast<uInt>(tmp.size());
                ds.next_out = redef.data();
                ds.avail_out = static_cast<uInt>(redef.size());
                int dr = deflate(&ds, Z_FINISH);
                uInt rlen = ds.total_out;
                deflateEnd(&ds);
                if (dr == Z_STREAM_END && rlen == csz && std::memcmp(redef.data(), data + zoff, csz) == 0) {
                    if (total_inf + tmp.size() > (256ULL << 20)) return 0;
                    total_inf += tmp.size();
                    patches.push_back(GitPatch{static_cast<uint64_t>(zoff), csz, static_cast<uint32_t>(tmp.size()), static_cast<uint8_t>(lvl), std::move(tmp)});
                    return csz;
                }
            }
        }
        return 0;
    };

    if (is_loose) {
        try_zlib_at(0);
    } else {
        uint32_t n_obj = rd_be32(data + 8);
        size_t pos = 12;
        for (uint32_t oi = 0; oi < n_obj && pos + 20 < len; ++oi) {
            uint8_t c = data[pos++];
            uint8_t obj_type = (c >> 4) & 7u;
            while ((c & 0x80u) && pos < len) c = data[pos++];
            if (obj_type == 6) { // OFS_DELTA
                while (pos < len && (data[pos++] & 0x80u)) {}
            } else if (obj_type == 7) { // REF_DELTA
                pos += 20;
            }
            if (pos >= len) break;
            size_t adv = try_zlib_at(pos);
            if (adv == 0) break;
            pos += adv;
        }
    }
    if (patches.empty()) return res;

    ByteVec tr;
    tr.reserve(4 + patches.size() * 17 + len + total_inf);
    wr_le32(tr, static_cast<uint32_t>(patches.size()));
    for (const auto& p : patches) {
        wr_le64(tr, p.off);
        wr_le32(tr, p.csize);
        wr_le32(tr, p.usize);
        tr.push_back(p.lvl);
    }
    size_t cur = 0;
    for (auto& p : patches) {
        tr.insert(tr.end(), data + cur, data + p.off);
        tr.insert(tr.end(), p.raw.begin(), p.raw.end());
        ByteVec().swap(p.raw);
        cur = static_cast<size_t>(p.off) + p.csize;
    }
    tr.insert(tr.end(), data + cur, data + len);

    size_t raw_probe = fast_probe_comp_size(data, len, true);
    if (raw_probe < 1024) return res;
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), true)) return res;
    res.applied = true;
    res.fmt_id = FMT_GIT_OBJ;
    res.inner_codec = 0;
    res.data = std::move(tr);
    return res;
}

inline bool decode_git_obj(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    return decode_pdf_stream(src, len, expected_orig, out);
}

// ============================================================================
// 9. Standalone Gzip Preflate Preconditioner (FMT_GZIP_PREFLATE)
// ============================================================================
inline SfpResult encode_gzip_preflate(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 64 || data[0] != 0x1F || data[1] != 0x8B || data[2] != 0x08) return res;
    uint8_t flg = data[3];
    if (flg & 0xE0u) return res; // reserved bits

    size_t pos = 10;
    if (flg & 0x04u) { // FEXTRA
        if (pos + 2 > len) return res;
        uint16_t xlen = rd_le16(data + pos);
        pos += 2 + xlen;
    }
    if (flg & 0x08u) { // FNAME
        while (pos < len && data[pos] != 0) ++pos;
        if (pos >= len) return res;
        ++pos;
    }
    if (flg & 0x10u) { // FCOMMENT
        while (pos < len && data[pos] != 0) ++pos;
        if (pos >= len) return res;
        ++pos;
    }
    if (flg & 0x02u) { // FHCRC
        pos += 2;
    }
    if (pos + 8 >= len) return res;

    size_t deflate_len = len - pos - 8;
    std::vector<unsigned char> unpacked, recon_meta, re_comp;
    if (!preflate_decode(unpacked, recon_meta, data + pos, deflate_len, precond::choose_preflate_metablock_size(deflate_len))) return res;
    if (unpacked.empty()) return res;
    if (!preflate_reencode(re_comp, recon_meta, unpacked)) return res;
    if (re_comp.size() != deflate_len || std::memcmp(re_comp.data(), data + pos, deflate_len) != 0) return res;

    ByteVec tr;
    tr.reserve(8 + pos + 8 + recon_meta.size() + unpacked.size());
    wr_le32(tr, static_cast<uint32_t>(pos));
    wr_le32(tr, static_cast<uint32_t>(recon_meta.size()));
    tr.insert(tr.end(), data, data + pos);
    tr.insert(tr.end(), data + len - 8, data + len);
    tr.insert(tr.end(), recon_meta.begin(), recon_meta.end());
    tr.insert(tr.end(), unpacked.begin(), unpacked.end());

    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), true)) return res;
    res.applied = true;
    res.fmt_id = FMT_GZIP_PREFLATE;
    res.inner_codec = 0; // BSC
    res.data = std::move(tr);
    return res;
}

inline bool decode_gzip_preflate(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len < 16) return false;
    uint32_t hdr_len = rd_le32(src);
    uint32_t recon_len = rd_le32(src + 4);
    size_t pos = 8;
    if (pos + hdr_len + 8ULL + recon_len > len) return false;
    const uint8_t* hdr = src + pos; pos += hdr_len;
    const uint8_t* trl = src + pos; pos += 8;
    const unsigned char* recon_ptr = src + pos; pos += recon_len;
    const unsigned char* unpacked_ptr = src + pos;
    const size_t unpacked_len = len - pos;
    std::vector<unsigned char> re_comp;
    if (!preflate_reencode(re_comp, recon_ptr, recon_len, unpacked_ptr, unpacked_len)) return false;

    out.clear();
    out.reserve(hdr_len + re_comp.size() + 8);
    out.insert(out.end(), hdr, hdr + hdr_len);
    out.insert(out.end(), re_comp.begin(), re_comp.end());
    out.insert(out.end(), trl, trl + 8);
    return out.size() == expected_orig;
}

// ============================================================================
// Unified Dispatcher
// ============================================================================
// ============================================================================
// Unified Dispatcher
// ============================================================================
// ============================================================================
// Unified Dispatcher
// ============================================================================
// ============================================================================
// Unified Dispatcher
// ============================================================================
// ============================================================================
// Unified Dispatcher
// ============================================================================
// ============================================================================
// 17. Per-File PNG IDAT Preflate Preconditioner (FMT_PNG_PREFLATE = 17)
// ============================================================================
inline uint32_t png_crc32(const uint8_t* data, size_t len, uint32_t seed = 0xFFFFFFFFu) {
    // Use libz's slicing-by-4/8 crc32() while preserving raw-inverted seed/return convention.
    return static_cast<uint32_t>(::crc32(seed ^ 0xFFFFFFFFu, data, static_cast<uInt>(len)));
}

inline uint8_t png_paeth(uint8_t a, uint8_t b, uint8_t c) {
    int ia = static_cast<int>(a), ib = static_cast<int>(b), ic = static_cast<int>(c);
    int pa = ib - ic;
    int pb = ia - ic;
    int pc = pa + pb;
    pa = (pa < 0) ? -pa : pa;
    pb = (pb < 0) ? -pb : pb;
    pc = (pc < 0) ? -pc : pc;
    int use_a = (pa <= pb) & (pa <= pc);
    int use_b = (~use_a) & (pb <= pc);
    return static_cast<uint8_t>(use_a ? a : (use_b ? b : c));
}

inline bool png_unfilter_rows(const uint8_t* __restrict scanlines, size_t height, size_t stride, size_t bpp,
                              ByteVec& filters_out, ByteVec& raw_out) {
    filters_out.resize(height);
    raw_out.resize(height * stride);
    const size_t row_in = 1 + stride;
    for (size_t y = 0; y < height; ++y) {
        const uint8_t* __restrict src = scanlines + y * row_in;
        uint8_t f = src[0];
        if (f > 4) return false;
        filters_out[y] = f;
        const uint8_t* __restrict in = src + 1;
        uint8_t* __restrict out = raw_out.data() + y * stride;
        const uint8_t* __restrict prev = (y > 0) ? (raw_out.data() + (y - 1) * stride) : nullptr;
        switch (f) {
            case 0: // None
                std::memcpy(out, in, stride);
                break;
            case 1: // Sub
                for (size_t x = 0; x < bpp && x < stride; ++x) out[x] = in[x];
                for (size_t x = bpp; x < stride; ++x) {
                    out[x] = static_cast<uint8_t>(in[x] + out[x - bpp]);
                }
                break;
            case 2: // Up
                if (prev) {
                    size_t x = 0;
#ifdef __AVX2__
                    for (; x + 32 <= stride; x += 32) {
                        __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + x));
                        __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + x));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + x), _mm256_add_epi8(a, b));
                    }
#elif defined(__SSE2__)
                    for (; x + 16 <= stride; x += 16) {
                        __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + x));
                        __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(prev + x));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x), _mm_add_epi8(a, b));
                    }
#endif
                    for (; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] + prev[x]);
                    }
                } else {
                    std::memcpy(out, in, stride);
                }
                break;
            case 3: // Avg
                if (prev) {
                    for (size_t x = 0; x < bpp && x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] + (prev[x] >> 1));
                    }
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] + ((static_cast<unsigned>(out[x - bpp]) + static_cast<unsigned>(prev[x])) >> 1));
                    }
                } else {
                    for (size_t x = 0; x < bpp && x < stride; ++x) out[x] = in[x];
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] + (out[x - bpp] >> 1));
                    }
                }
                break;
            case 4: // Paeth
                if (prev) {
                    for (size_t x = 0; x < bpp && x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] + prev[x]);
                    }
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] + png_paeth(out[x - bpp], prev[x], prev[x - bpp]));
                    }
                } else {
                    for (size_t x = 0; x < bpp && x < stride; ++x) out[x] = in[x];
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] + out[x - bpp]);
                    }
                }
                break;
        }
    }
    return true;
}

inline void png_refilter_rows(const uint8_t* __restrict filters, const uint8_t* __restrict raw, size_t height, size_t stride, size_t bpp,
                              std::vector<unsigned char>& scanlines_out) {
    const size_t row_out = 1 + stride;
    scanlines_out.resize(height * row_out);
    #pragma omp parallel for schedule(static) if(height >= 256 && !omp_in_parallel())
    for (int64_t yi = 0; yi < static_cast<int64_t>(height); ++yi) {
        const size_t y = static_cast<size_t>(yi);
        uint8_t f = filters[y];
        uint8_t* __restrict dst = scanlines_out.data() + y * row_out;
        dst[0] = f;
        const uint8_t* __restrict in = raw + y * stride;
        uint8_t* __restrict out = dst + 1;
        const uint8_t* __restrict prev = (y > 0) ? (raw + (y - 1) * stride) : nullptr;
        switch (f) {
            case 0:
                std::memcpy(out, in, stride);
                break;
            case 1: {
                for (size_t x = 0; x < bpp && x < stride; ++x) out[x] = in[x];
                for (size_t x = bpp; x < stride; ++x) {
                    out[x] = static_cast<uint8_t>(in[x] - in[x - bpp]);
                }
                break;
            }
            case 2:
                if (prev) {
                    for (size_t x = 0; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] - prev[x]);
                    }
                } else {
                    std::memcpy(out, in, stride);
                }
                break;
            case 3:
                if (prev) {
                    for (size_t x = 0; x < bpp && x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] - (prev[x] >> 1));
                    }
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] - ((static_cast<unsigned>(in[x - bpp]) + static_cast<unsigned>(prev[x])) >> 1));
                    }
                } else {
                    for (size_t x = 0; x < bpp && x < stride; ++x) out[x] = in[x];
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] - (in[x - bpp] >> 1));
                    }
                }
                break;
            case 4:
                if (prev) {
                    for (size_t x = 0; x < bpp && x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] - prev[x]);
                    }
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] - png_paeth(in[x - bpp], prev[x], prev[x - bpp]));
                    }
                } else {
                    for (size_t x = 0; x < bpp && x < stride; ++x) out[x] = in[x];
                    for (size_t x = bpp; x < stride; ++x) {
                        out[x] = static_cast<uint8_t>(in[x] - in[x - bpp]);
                    }
                }
                break;
        }
    }
}

inline bool zlib_raw_inflate_bounded(const uint8_t* src, size_t len, size_t max_out, std::vector<unsigned char>& out) {
    out.clear();
    if (!src || len == 0 || max_out == 0) return false;
    z_stream zs;
    std::memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, -15) != Z_OK) return false;
    zs.next_in = const_cast<Bytef*>(src);
    zs.avail_in = static_cast<uInt>(len);
    uint8_t tmp[65536];
    int ret = Z_OK;
    do {
        zs.next_out = tmp;
        zs.avail_out = static_cast<uInt>(sizeof(tmp));
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            inflateEnd(&zs);
            out.clear();
            return false;
        }
        size_t got = sizeof(tmp) - zs.avail_out;
        if (got > 0) {
            if (out.size() + got > max_out) {
                inflateEnd(&zs);
                out.clear();
                return false;
            }
            out.insert(out.end(), tmp, tmp + got);
        }
        if (zs.avail_in == 0 && ret == Z_OK && got == 0) {
            inflateEnd(&zs);
            out.clear();
            return false;
        }
    } while (ret != Z_STREAM_END);
    inflateEnd(&zs);
    return !out.empty() && out.size() <= max_out;
}

inline SfpResult encode_png_preflate(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || codecs::g_comp_level < 5) return res;
    if (len < 16384 || len > (32ULL << 20)) return res;
    static const uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (std::memcmp(data, kPngSig, 8) != 0) return res;

    struct ChunkRec {
        uint8_t is_idat;
        uint32_t clen;
    };
    std::vector<ChunkRec> chunks;
    ByteVec non_idat;
    std::vector<unsigned char> zlib_bytes;
    uint32_t width = 0, height = 0;
    uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    bool seen_ihdr = false, seen_iend = false;
    uint64_t orig_idat_total = 0;

    size_t pos = 8;
    while (pos + 12 <= len) {
        uint32_t clen = rd_be32(data + pos);
        if (clen > len - pos - 12) return res;
        const uint8_t* ctype = data + pos + 4;
        const uint8_t* cdata = data + pos + 8;
        const bool is_ihdr = (std::memcmp(ctype, "IHDR", 4) == 0);
        const bool is_idat = (std::memcmp(ctype, "IDAT", 4) == 0);
        const bool is_iend = (std::memcmp(ctype, "IEND", 4) == 0);

        if (!seen_ihdr) {
            if (!is_ihdr || clen != 13) return res;
            width = rd_be32(cdata);
            height = rd_be32(cdata + 4);
            bit_depth = cdata[8];
            color_type = cdata[9];
            uint8_t comp_method = cdata[10];
            uint8_t filter_method = cdata[11];
            interlace = cdata[12];
            if (width == 0 || height == 0 || comp_method != 0 || filter_method != 0) return res;
            seen_ihdr = true;
        }
        if (is_idat) {
            chunks.push_back(ChunkRec{1, clen});
            zlib_bytes.insert(zlib_bytes.end(), cdata, cdata + clen);
            orig_idat_total += clen;
        } else {
            chunks.push_back(ChunkRec{0, clen});
            non_idat.insert(non_idat.end(), ctype, ctype + 4 + clen + 4);
        }
        pos += 12 + clen;
        if (is_iend) {
            seen_iend = true;
            break;
        }
    }
    if (!seen_ihdr || !seen_iend || pos != len || orig_idat_total < 64) return res;
    if (zlib_bytes.size() < 6) return res;

    // Validate 2-byte zlib header (RFC 1950), no preset dictionary
    uint8_t cmf = zlib_bytes[0], flg = zlib_bytes[1];
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u ||
        (((static_cast<uint16_t>(cmf) << 8) | flg) % 31u) != 0u ||
        (flg & 0x20u) != 0u) {
        return res;
    }

    const uint8_t zhdr0 = zlib_bytes[0], zhdr1 = zlib_bytes[1];
    uint8_t adler[4];
    std::memcpy(adler, zlib_bytes.data() + zlib_bytes.size() - 4, 4);
    const size_t deflate_len = zlib_bytes.size() - 6;
    const uint64_t max_ratio = (codecs::g_comp_level >= 9) ? 32ULL : 20ULL;
    const size_t max_unpacked = static_cast<size_t>(std::min<uint64_t>(32ULL << 20, orig_idat_total * max_ratio));

    // Exact pre-inflate dimension/ratio gate (0.00%-loss: identical limits as post-preflate check)
    if (interlace == 0) {
        uint64_t bits_per_pixel = 0;
        if (color_type == 0 || color_type == 3) bits_per_pixel = bit_depth;
        else if (color_type == 2) bits_per_pixel = static_cast<uint64_t>(bit_depth) * 3ULL;
        else if (color_type == 4) bits_per_pixel = static_cast<uint64_t>(bit_depth) * 2ULL;
        else if (color_type == 6) bits_per_pixel = static_cast<uint64_t>(bit_depth) * 4ULL;
        if (bits_per_pixel > 0) {
            uint64_t row_bytes = (static_cast<uint64_t>(width) * bits_per_pixel + 7ULL) / 8ULL;
            uint64_t expected_raw = static_cast<uint64_t>(height) * (1ULL + row_bytes);
            if (expected_raw > (32ULL << 20) || expected_raw > orig_idat_total * max_ratio) {
                return res;
            }
        }
    }

    // Mathematically 0.00%-loss lower-bound pre-screen before expensive preflate_decode:
    // Fast bounded raw-deflate inflate + exact same unfilter & probe check.
    // Since recon_meta.size() >= 0, if best_est_c >= orig_idat_total * win_mult it is
    // guaranteed to fail the win gate even after preflate_decode runs.
    std::vector<unsigned char> unpacked_probe;
    if (!zlib_raw_inflate_bounded(zlib_bytes.data() + 2, deflate_len, max_unpacked, unpacked_probe)) {
        return res;
    }

    // Optional fast CPU row-unfiltering for 8-bit non-interlaced RGB/RGBA/Gray/GA
    uint8_t bpp = 0;
    uint8_t flags = 0;
    if (interlace == 0 && bit_depth == 8) {
        if (color_type == 0) bpp = 1;
        else if (color_type == 4) bpp = 2;
        else if (color_type == 2) bpp = 3;
        else if (color_type == 6) bpp = 4;
    }
    ByteVec filters, raw_pixels;
    bool can_unfilter = false;
    if (bpp > 0) {
        const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(bpp);
        if (height > 0 && stride > 0 && unpacked_probe.size() == static_cast<size_t>(height) * (1 + stride)) {
            if (png_unfilter_rows(unpacked_probe.data(), height, stride, bpp, filters, raw_pixels)) {
                can_unfilter = true;
            }
        }
    }

    const size_t orig_sample_c = fast_probe_comp_size(unpacked_probe.data(), unpacked_probe.size(), false, 0, 2);
    const double orig_est_c = static_cast<double>(orig_sample_c) * static_cast<double>(unpacked_probe.size())
                            / static_cast<double>(std::min<size_t>(unpacked_probe.size(), 196608ULL));
    double best_est_c = orig_est_c;

    if (can_unfilter) {
        size_t zero_f = 0;
        for (uint8_t f : filters) {
            if (f == 0) ++zero_f;
        }
        if (zero_f * 100ULL < filters.size() * 85ULL) {
            const size_t raw_sample_c = fast_probe_comp_size(raw_pixels.data(), raw_pixels.size(), false, 0, 2);
            const double raw_est_c = static_cast<double>(raw_sample_c) * static_cast<double>(raw_pixels.size())
                                   / static_cast<double>(std::min<size_t>(raw_pixels.size(), 196608ULL))
                                   + static_cast<double>(filters.size()) * 0.25;
            if (raw_est_c < orig_est_c * 0.99) {
                flags |= 1u;
                best_est_c = raw_est_c;
            }
        }
    }

    // Fast win gate BEFORE preflate_decode (exact lower bound: assumes recon_meta.size() == 0)
    // At L7-L8 use 0.98; at L9 use 1.12 to keep cross-file sprite-sheet wins while
    // rejecting noisy/low-gain PNGs that bloat decode time.
    const double win_mult = (codecs::g_comp_level >= 9) ? 1.12 : 0.98;
    if (best_est_c >= static_cast<double>(orig_idat_total) * win_mult) {
        return res;
    }

    const size_t probe_sz = unpacked_probe.size();
    std::vector<unsigned char>().swap(unpacked_probe);

    const uint64_t max_recon_pct = (codecs::g_comp_level >= 9) ? 68ULL : 90ULL;
    const size_t lim_pct = static_cast<size_t>((orig_idat_total * max_recon_pct) / 100ULL);
    const double rem_win = static_cast<double>(orig_idat_total) * win_mult - best_est_c;
    const size_t lim_win = (rem_win > 1.0) ? static_cast<size_t>(rem_win) : 1u;
    const size_t max_recon = std::min(lim_pct, lim_win);

    std::vector<unsigned char> unpacked, recon_meta;
    if (!preflate_decode(unpacked, recon_meta, zlib_bytes.data() + 2, deflate_len,
                         precond::choose_preflate_metablock_size(deflate_len), max_recon)) return res;
    if (unpacked.empty() || unpacked.size() != probe_sz) return res;
    if (unpacked.size() > (32ULL << 20) || unpacked.size() > orig_idat_total * max_ratio) return res;
    if (recon_meta.size() >= (orig_idat_total * max_recon_pct) / 100ULL) return res;

    if (static_cast<double>(recon_meta.size()) + best_est_c >= static_cast<double>(orig_idat_total) * win_mult) {
        return res;
    }

    // Mandatory byte-for-byte self-check (only for PNGs that pass the win gate)
    std::vector<unsigned char> re_comp;
    if (!preflate_reencode(re_comp, recon_meta, unpacked)) return res;
    if (re_comp.size() != deflate_len || std::memcmp(re_comp.data(), zlib_bytes.data() + 2, deflate_len) != 0) return res;

    ByteVec tr;
    const size_t payload_sz = (flags & 1u) ? (filters.size() + raw_pixels.size()) : unpacked.size();
    tr.reserve(32 + chunks.size() * 5 + non_idat.size() + recon_meta.size() + payload_sz);
    wr_le32(tr, width);
    wr_le32(tr, height);
    tr.push_back(bpp);
    tr.push_back(flags);
    tr.push_back(zhdr0);
    tr.push_back(zhdr1);
    tr.insert(tr.end(), adler, adler + 4);
    wr_le32(tr, static_cast<uint32_t>(chunks.size()));
    wr_le32(tr, static_cast<uint32_t>(non_idat.size()));
    wr_le32(tr, static_cast<uint32_t>(recon_meta.size()));
    for (const auto& ch : chunks) {
        tr.push_back(ch.is_idat);
        wr_le32(tr, ch.clen);
    }
    tr.insert(tr.end(), non_idat.begin(), non_idat.end());
    tr.insert(tr.end(), recon_meta.begin(), recon_meta.end());
    if (flags & 1u) {
        tr.insert(tr.end(), filters.begin(), filters.end());
        tr.insert(tr.end(), raw_pixels.begin(), raw_pixels.end());
    } else {
        tr.insert(tr.end(), unpacked.begin(), unpacked.end());
    }

    res.applied = true;
    res.fmt_id = FMT_PNG_PREFLATE;
    res.inner_codec = 5; // Single-pass LZMA2 (lc=0, lp=2, pb=2)
    res.data = std::move(tr);
    return res;
}

inline bool decode_png_preflate(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (!src || len < 28) return false;
    uint32_t width = rd_le32(src);
    uint32_t height = rd_le32(src + 4);
    uint8_t bpp = src[8];
    uint8_t flags = src[9];
    uint8_t zhdr0 = src[10], zhdr1 = src[11];
    uint8_t adler[4];
    std::memcpy(adler, src + 12, 4);
    uint32_t num_chunks = rd_le32(src + 16);
    uint32_t non_idat_len = rd_le32(src + 20);
    uint32_t recon_len = rd_le32(src + 24);
    size_t pos = 28;
    if (num_chunks == 0 || static_cast<uint64_t>(num_chunks) * 5ULL > len - pos) return false;

    const uint8_t* chunks_ptr = src + pos;
    pos += static_cast<size_t>(num_chunks) * 5ULL;
    if (non_idat_len > len - pos) return false;
    const uint8_t* non_idat_ptr = src + pos;
    pos += non_idat_len;
    if (recon_len > len - pos) return false;
    const unsigned char* recon_meta_ptr = src + pos;
    pos += recon_len;

    std::vector<unsigned char> unpacked;
    const unsigned char* unpacked_ptr = nullptr;
    size_t unpacked_sz = 0;
    if (flags & 1u) {
        if (bpp == 0 || width == 0 || height == 0) return false;
        const size_t stride = static_cast<size_t>(width) * static_cast<size_t>(bpp);
        if (height > len - pos) return false;
        const uint8_t* filters = src + pos;
        pos += height;
        if (static_cast<uint64_t>(height) * static_cast<uint64_t>(stride) != len - pos) return false;
        png_refilter_rows(filters, src + pos, height, stride, bpp, unpacked);
        unpacked_ptr = unpacked.data();
        unpacked_sz = unpacked.size();
    } else {
        unpacked_ptr = src + pos;
        unpacked_sz = len - pos;
    }

    std::vector<unsigned char> re_comp;
    if (!preflate_reencode(re_comp, recon_meta_ptr, recon_len, unpacked_ptr, unpacked_sz)) return false;

    const uint8_t zhdr[2] = {zhdr0, zhdr1};
    const size_t total_z = 2 + re_comp.size() + 4;

    static const uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    out.resize(static_cast<size_t>(expected_orig));
    uint8_t* wp = out.data();
    size_t out_rem = out.size();
    auto append = [&](const uint8_t* p, size_t n) -> bool {
        if (n > out_rem) return false;
        if (n > 0) { std::memcpy(wp, p, n); wp += n; out_rem -= n; }
        return true;
    };
    if (!append(kPngSig, 8)) return false;

    size_t z_off = 0, n_off = 0;
    for (uint32_t i = 0; i < num_chunks; ++i) {
        const uint8_t is_idat = chunks_ptr[static_cast<size_t>(i) * 5ULL];
        const uint32_t clen = rd_le32(chunks_ptr + static_cast<size_t>(i) * 5ULL + 1);
        uint8_t len_be[4] = {
            static_cast<uint8_t>((clen >> 24) & 0xFFu),
            static_cast<uint8_t>((clen >> 16) & 0xFFu),
            static_cast<uint8_t>((clen >> 8) & 0xFFu),
            static_cast<uint8_t>(clen & 0xFFu)
        };
        if (!append(len_be, 4)) return false;
        if (is_idat) {
            if (clen > total_z - z_off) return false;
            static const uint8_t kIdat[4] = {'I', 'D', 'A', 'T'};
            uint32_t crc = png_crc32(kIdat, 4, 0xFFFFFFFFu) ^ 0xFFFFFFFFu;
            if (!append(kIdat, 4)) return false;
            size_t rem = clen;
            size_t cur = z_off;
            if (rem > 0 && cur < 2) {
                size_t take = std::min(rem, size_t(2) - cur);
                crc = png_crc32(zhdr + cur, take, crc);
                if (!append(zhdr + cur, take)) return false;
                cur += take;
                rem -= take;
                if (rem > 0) crc ^= 0xFFFFFFFFu;
            }
            if (rem > 0 && cur >= 2 && cur < 2 + re_comp.size()) {
                size_t body_off = cur - 2;
                size_t take = std::min(rem, re_comp.size() - body_off);
                crc = png_crc32(re_comp.data() + body_off, take, crc);
                if (!append(re_comp.data() + body_off, take)) return false;
                cur += take;
                rem -= take;
                if (rem > 0) crc ^= 0xFFFFFFFFu;
            }
            if (rem > 0) {
                size_t tr_off = cur - (2 + re_comp.size());
                crc = png_crc32(adler + tr_off, rem, crc);
                if (!append(adler + tr_off, rem)) return false;
                cur += rem;
            }
            uint8_t crc_be[4] = {
                static_cast<uint8_t>((crc >> 24) & 0xFFu),
                static_cast<uint8_t>((crc >> 16) & 0xFFu),
                static_cast<uint8_t>((crc >> 8) & 0xFFu),
                static_cast<uint8_t>(crc & 0xFFu)
            };
            if (!append(crc_be, 4)) return false;
            z_off = cur;
        } else {
            const size_t raw_chunk_sz = static_cast<size_t>(clen) + 8;
            if (n_off + raw_chunk_sz > non_idat_len) return false;
            if (!append(non_idat_ptr + n_off, raw_chunk_sz)) return false;
            n_off += raw_chunk_sz;
        }
    }
    return z_off == total_z && n_off == non_idat_len && out_rem == 0;
}

// ============================================================================
// Forward declarations for formats defined below sfp_encode
// ============================================================================
inline bool encode_dds_bcn(const uint8_t* data, size_t len, SfpResult& res);
inline SfpResult encode_dex(const uint8_t* data, size_t len);
inline SfpResult encode_ttf_font(const uint8_t* data, size_t len);
inline bool encode_mesh_3d(const uint8_t* data, size_t len, SfpResult& res);
inline SfpResult encode_sourcemap(const uint8_t* data, size_t len);
inline SfpResult encode_pe_split(const uint8_t* data, size_t len, bool vs_bcj = false);
inline SfpResult encode_elf_split(const uint8_t* data, size_t len);
inline SfpResult encode_macho64_split(const uint8_t* data, size_t len);
inline SfpResult encode_wasm_split(const uint8_t* data, size_t len);
inline SfpResult encode_class_split(const uint8_t* data, size_t len);
inline SfpResult encode_ar_split(const uint8_t* data, size_t len);
inline SfpResult encode_riff_split(const uint8_t* data, size_t len);
inline SfpResult encode_tiff_split(const uint8_t* data, size_t len);
inline SfpResult encode_coff_obj_split(const uint8_t* data, size_t len);
inline SfpResult encode_dxbc_split(const uint8_t* data, size_t len);
inline SfpResult encode_glb_split(const uint8_t* data, size_t len);
inline SfpResult encode_iff_split(const uint8_t* data, size_t len);
inline SfpResult encode_pcap_split(const uint8_t* data, size_t len);
inline SfpResult encode_ppm_ycocg(const uint8_t* data, size_t len);
inline SfpResult encode_utf16_split(const uint8_t* data, size_t len);
inline SfpResult encode_bmp_ycocg(const uint8_t* data, size_t len);
inline SfpResult encode_tga_ycocg(const uint8_t* data, size_t len);

// ============================================================================
// Unified Dispatcher
// ============================================================================
inline SfpResult sfp_encode(const uint8_t* data, size_t len, bool /*ultra_mode*/) {
    if (!data || len < 1024) return SfpResult{};
    if (len >= 128 + 256 * 8 && std::memcmp(data, "DDS ", 4) == 0) {
        SfpResult r;
        if (encode_dds_bcn(data, len, r)) return r;
    }
    if (len >= 112 && std::memcmp(data, "dex\n03", 6) == 0) {
        if (auto r = encode_dex(data, len); r.applied) return r;
    }
    if (rd_be32(data) == 0x00010000u || rd_be32(data) == 0x4F54544Fu) {
        if (auto r = encode_ttf_font(data, len); r.applied) return r;
    }
    if (len >= 84 + 256 * 50 && 84ULL + static_cast<uint64_t>(rd_le32(data + 80)) * 50ULL == len) {
        SfpResult r;
        if (encode_mesh_3d(data, len, r)) return r;
    }
    if (len >= 16 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WAVE", 4) == 0) {
        if (auto r = encode_wav_lpc(data, len); r.applied) return r;
    }
    if (len >= 8192 && std::memcmp(data, "SQLite format 3\0", 16) == 0) {
        if (auto r = encode_sqlite(data, len); r.applied) return r;
    }
    if (len >= 1024 && std::memcmp(data, "%PDF-", 5) == 0) {
        if (auto r = encode_pdf_stream(data, len); r.applied) return r;
    }
    if (len >= 16384 && len <= (32ULL << 20) && codecs::g_comp_level >= 5 &&
        std::memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) {
        if (auto r = encode_png_preflate(data, len); r.applied) return r;
    }
    if (len >= 64 && data[0] == 0x1F && data[1] == 0x8B && data[2] == 0x08) {
        if (auto r = encode_gzip_preflate(data, len); r.applied) return r;
    }
    if (len >= 1024 && std::memcmp(data, "PAR1", 4) == 0 && std::memcmp(data + len - 4, "PAR1", 4) == 0) {
        if (auto r = encode_parquet(data, len); r.applied) return r;
    }
    if ((len >= 32 && std::memcmp(data, "PACK\x00\x00\x00", 7) == 0) ||
        (data[0] == 0x78 && (data[1] == 0x01 || data[1] == 0x9C || data[1] == 0xDA))) {
        if (auto r = encode_git_obj(data, len); r.applied) return r;
    }
    if (data[0] == '@') {
        if (auto r = encode_fastq(data, len); r.applied) return r;
    }
    if (len >= 32768 && data[0] == 'M' && data[1] == 'Z') {
        if (auto r = encode_pe_split(data, len); r.applied) return r;
    }
    if (len >= 32768 && data[0] == 0x7F && data[1] == 'E' && data[2] == 'L' && data[3] == 'F') {
        if (auto r = encode_elf_split(data, len); r.applied) return r;
    }
    if (len >= 32768 && rd_le32(data) == 0xFEEDFACFu) {
        if (auto r = encode_macho64_split(data, len); r.applied) return r;
    }
    if (len >= 4096 && std::memcmp(data, "\x00asm\x01\x00\x00\x00", 8) == 0) {
        if (auto r = encode_wasm_split(data, len); r.applied) return r;
    }
    if (len >= 4096 && rd_be32(data) == 0xCAFEBABEu) {
        if (auto r = encode_class_split(data, len); r.applied) return r;
    }
    if (len >= 4096 && std::memcmp(data, "!<arch>\n", 8) == 0) {
        if (auto r = encode_ar_split(data, len); r.applied) return r;
    }
    if (len >= 32768 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WAVE", 4) != 0) {
        if (auto r = encode_riff_split(data, len); r.applied) return r;
    }
    if (len >= 32768 && ((data[0] == 'I' && data[1] == 'I' && data[2] == 42 && data[3] == 0) ||
                         (data[0] == 'M' && data[1] == 'M' && data[2] == 0 && data[3] == 42))) {
        if (auto r = encode_tiff_split(data, len); r.applied) return r;
    }
    if (len >= 4096) {
        uint16_t mach = rd_le16(data);
        if ((mach == 0x8664u || mach == 0x014Cu || mach == 0xAA64u) && rd_le16(data + 16) == 0) {
            if (auto r = encode_coff_obj_split(data, len); r.applied) return r;
        }
    }
    if (len >= 4096 && std::memcmp(data, "DXBC", 4) == 0) {
        if (auto r = encode_dxbc_split(data, len); r.applied) return r;
    }
    if (len >= 4096 && rd_le32(data) == 0x46546C67u && rd_le32(data + 4) == 2u) {
        if (auto r = encode_glb_split(data, len); r.applied) return r;
    }
    if (len >= 32768 && std::memcmp(data, "FORM", 4) == 0) {
        if (auto r = encode_iff_split(data, len); r.applied) return r;
    }
    if (len >= 4096) {
        uint32_t pm = rd_le32(data);
        if (pm == 0xA1B2C3D4u || pm == 0xD4C3B2A1u || pm == 0xA1B23C4Du || pm == 0x4D3CB2A1u) {
            if (auto r = encode_pcap_split(data, len); r.applied) return r;
        }
    }
    if (len >= 4096 && data[0] == 'P' && data[1] == '6' && (data[2] == ' ' || data[2] == '\n' || data[2] == '\r' || data[2] == '\t')) {
        if (auto r = encode_ppm_ycocg(data, len); r.applied) return r;
    }
    if (len >= 16384 && data[0] == 'B' && data[1] == 'M') {
        if (auto r = encode_bmp_ycocg(data, len); r.applied) return r;
    }
    if (len >= 18 + 64 && data[1] == 0 && data[2] == 2 && (data[16] == 24 || data[16] == 32)) {
        if (auto r = encode_tga_ycocg(data, len); r.applied) return r;
    }
    if (len >= 16384 && (data[0] == '{' || data[0] == ' ' || data[0] == '\n' || data[0] == '\r' || data[0] == '\t')) {
        if (auto r = encode_sourcemap(data, len); r.applied) return r;
    }
    if (len >= 16384) {
        if (auto r = encode_float_bp(data, len); r.applied) return r;
    }
    if (len >= 4096) {
        if (auto r = encode_utf16_split(data, len); r.applied) return r;
    }
    if (len >= 8192) {
        if (auto r = encode_csv_col(data, len); r.applied) return r;
    }
    return SfpResult{};
}

// 11. DDS BC1/BC3/BC7 GPU Texture Plane Separation (FMT_DDS_BCN)
inline bool encode_dds_bcn(const uint8_t* data, size_t len, SfpResult& res) {
    if (!data || len < 128 + 256 * 8) return false;
    if (data[0] != 'D' || data[1] != 'D' || data[2] != 'S' || data[3] != ' ') return false;
    if (rd_le32(data + 4) != 124) return false;
    uint32_t fourcc = rd_le32(data + 84);
    size_t hdr_len = 128;
    uint8_t mode = 0;
    size_t block_sz = 0;
    if (fourcc == 0x31545844u) { // DXT1
        mode = 1; block_sz = 8;
    } else if (fourcc == 0x35545844u) { // DXT5
        mode = 3; block_sz = 16;
    } else if (fourcc == 0x30315844u) { // DX10
        if (len < 148 + 256 * 8) return false;
        hdr_len = 148;
        uint32_t dxgi = rd_le32(data + 128);
        if (dxgi == 71 || dxgi == 72) { mode = 1; block_sz = 8; }
        else if (dxgi == 77 || dxgi == 78) { mode = 3; block_sz = 16; }
        else if (dxgi == 98 || dxgi == 99) { mode = 7; block_sz = 16; }
        else return false;
    } else {
        return false;
    }
    if ((len - hdr_len) % block_sz != 0) return false;
    size_t n_blocks = (len - hdr_len) / block_sz;
    if (n_blocks < 256) return false;

    ByteVec tr(5 + hdr_len + n_blocks * block_sz);
    uint32_t h32 = static_cast<uint32_t>(hdr_len);
    std::memcpy(tr.data(), &h32, 4);
    tr[4] = mode;
    std::memcpy(tr.data() + 5, data, hdr_len);
    const uint8_t* src = data + hdr_len;
    uint8_t* dst = tr.data() + 5 + hdr_len;
    if (!prism::gpu::PrismGpu::instance().dds_bcn_enc(src, dst, n_blocks, mode)) {
        if (mode == 1) {
            uint8_t* ep = dst;
            uint8_t* ix = dst + n_blocks * 4;
            for (size_t b = 0; b < n_blocks; ++b) {
                std::memcpy(ep + b * 4, src + b * 8, 4);
                std::memcpy(ix + b * 4, src + b * 8 + 4, 4);
            }
        } else if (mode == 3) {
            uint8_t* aep = dst;
            uint8_t* aix = dst + n_blocks * 2;
            uint8_t* cep = aix + n_blocks * 6;
            uint8_t* cix = cep + n_blocks * 4;
            for (size_t b = 0; b < n_blocks; ++b) {
                std::memcpy(aep + b * 2, src + b * 16, 2);
                std::memcpy(aix + b * 6, src + b * 16 + 2, 6);
                std::memcpy(cep + b * 4, src + b * 16 + 8, 4);
                std::memcpy(cix + b * 4, src + b * 16 + 12, 4);
            }
        } else {
            for (size_t p = 0; p < 16; ++p) {
                uint8_t* pl = dst + p * n_blocks;
                for (size_t b = 0; b < n_blocks; ++b) pl[b] = src[b * 16 + p];
            }
        }
    }
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return false;
    res.applied = true;
    res.fmt_id = FMT_DDS_BCN;
    res.inner_codec = 1; // LZMA2
    res.data = std::move(tr);
    return true;
}

inline bool decode_dds_bcn(const uint8_t* data, size_t len, size_t expected_orig, ByteVec& out) {
    if (!data || len < 5) return false;
    uint32_t hdr_len = rd_le32(data);
    uint8_t mode = data[4];
    size_t block_sz = (mode == 1) ? 8 : ((mode == 3 || mode == 7) ? 16 : 0);
    if (block_sz == 0 || hdr_len < 128 || len < 5 + hdr_len) return false;
    if (expected_orig < hdr_len || (expected_orig - hdr_len) % block_sz != 0) return false;
    size_t n_blocks = (expected_orig - hdr_len) / block_sz;
    if (len != 5 + hdr_len + n_blocks * block_sz) return false;
    out.resize(expected_orig);
    std::memcpy(out.data(), data + 5, hdr_len);
    const uint8_t* src = data + 5 + hdr_len;
    uint8_t* dst = out.data() + hdr_len;
    if (!prism::gpu::PrismGpu::instance().dds_bcn_dec(src, dst, n_blocks, mode)) {
        if (mode == 1) {
            const uint8_t* ep = src;
            const uint8_t* ix = src + n_blocks * 4;
            for (size_t b = 0; b < n_blocks; ++b) {
                std::memcpy(dst + b * 8, ep + b * 4, 4);
                std::memcpy(dst + b * 8 + 4, ix + b * 4, 4);
            }
        } else if (mode == 3) {
            const uint8_t* aep = src;
            const uint8_t* aix = src + n_blocks * 2;
            const uint8_t* cep = aix + n_blocks * 6;
            const uint8_t* cix = cep + n_blocks * 4;
            for (size_t b = 0; b < n_blocks; ++b) {
                std::memcpy(dst + b * 16, aep + b * 2, 2);
                std::memcpy(dst + b * 16 + 2, aix + b * 6, 6);
                std::memcpy(dst + b * 16 + 8, cep + b * 4, 4);
                std::memcpy(dst + b * 16 + 12, cix + b * 4, 4);
            }
        } else {
            for (size_t p = 0; p < 16; ++p) {
                const uint8_t* pl = src + p * n_blocks;
                for (size_t b = 0; b < n_blocks; ++b) dst[b * 16 + p] = pl[b];
            }
        }
    }
    return true;
}


// ============================================================================
// 12. Android Dalvik .dex Structural Transform (FMT_DEX)
// ============================================================================
inline void dex_delta_u32_encode(uint8_t* p, uint32_t count) {
    uint32_t prev = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t v = rd_le32(p + i * 4);
        uint32_t d = v - prev;
        std::memcpy(p + i * 4, &d, 4);
        prev = v;
    }
}

inline void dex_delta_u32_decode(uint8_t* p, uint32_t count) {
    uint32_t acc = 0;
    for (uint32_t i = 0; i < count; ++i) {
        acc += rd_le32(p + i * 4);
        std::memcpy(p + i * 4, &acc, 4);
    }
}

inline SfpResult encode_dex(const uint8_t* data, size_t len) {
    SfpResult res;
    if (len < 112 || std::memcmp(data, "dex\n03", 6) != 0) return res;
    if (rd_le32(data + 36) != 0x70 || rd_le32(data + 32) != static_cast<uint32_t>(len)) return res;

    ByteVec tr(data, data + len);
    auto valid_span = [&](uint32_t off, uint32_t count, uint64_t elem_sz) -> bool {
        return count > 0 && off >= 0x70 &&
               static_cast<uint64_t>(off) + static_cast<uint64_t>(count) * elem_sz <= len;
    };

    uint32_t str_cnt = rd_le32(data + 56), str_off = rd_le32(data + 60);
    if (valid_span(str_off, str_cnt, 4)) dex_delta_u32_encode(tr.data() + str_off, str_cnt);

    uint32_t type_cnt = rd_le32(data + 64), type_off = rd_le32(data + 68);
    if (valid_span(type_off, type_cnt, 4)) dex_delta_u32_encode(tr.data() + type_off, type_cnt);

    uint32_t proto_cnt = rd_le32(data + 72), proto_off = rd_le32(data + 76);
    if (valid_span(proto_off, proto_cnt, 12)) {
        ByteVec tmp(static_cast<size_t>(proto_cnt) * 12);
        const uint8_t* src = tr.data() + proto_off;
        for (uint32_t i = 0; i < proto_cnt; ++i) {
            std::memcpy(tmp.data() + (0 * proto_cnt + i) * 4, src + i * 12 + 0, 4);
            std::memcpy(tmp.data() + (1 * proto_cnt + i) * 4, src + i * 12 + 4, 4);
            std::memcpy(tmp.data() + (2 * proto_cnt + i) * 4, src + i * 12 + 8, 4);
        }
        std::memcpy(tr.data() + proto_off, tmp.data(), tmp.size());
    }

    uint32_t fld_cnt = rd_le32(data + 80), fld_off = rd_le32(data + 84);
    if (valid_span(fld_off, fld_cnt, 8)) {
        ByteVec tmp(static_cast<size_t>(fld_cnt) * 8);
        const uint8_t* src = tr.data() + fld_off;
        uint8_t* p0 = tmp.data();
        uint8_t* p1 = tmp.data() + static_cast<size_t>(fld_cnt) * 2;
        uint8_t* p2 = tmp.data() + static_cast<size_t>(fld_cnt) * 4;
        uint16_t prev_cls = 0;
        for (uint32_t i = 0; i < fld_cnt; ++i) {
            uint16_t cls = rd_le16(src + i * 8 + 0);
            uint16_t dcls = static_cast<uint16_t>(cls - prev_cls);
            prev_cls = cls;
            std::memcpy(p0 + i * 2, &dcls, 2);
            std::memcpy(p1 + i * 2, src + i * 8 + 2, 2);
            std::memcpy(p2 + i * 4, src + i * 8 + 4, 4);
        }
        std::memcpy(tr.data() + fld_off, tmp.data(), tmp.size());
    }

    uint32_t mth_cnt = rd_le32(data + 88), mth_off = rd_le32(data + 92);
    if (valid_span(mth_off, mth_cnt, 8)) {
        ByteVec tmp(static_cast<size_t>(mth_cnt) * 8);
        const uint8_t* src = tr.data() + mth_off;
        uint8_t* p0 = tmp.data();
        uint8_t* p1 = tmp.data() + static_cast<size_t>(mth_cnt) * 2;
        uint8_t* p2 = tmp.data() + static_cast<size_t>(mth_cnt) * 4;
        uint16_t prev_cls = 0;
        for (uint32_t i = 0; i < mth_cnt; ++i) {
            uint16_t cls = rd_le16(src + i * 8 + 0);
            uint16_t dcls = static_cast<uint16_t>(cls - prev_cls);
            prev_cls = cls;
            std::memcpy(p0 + i * 2, &dcls, 2);
            std::memcpy(p1 + i * 2, src + i * 8 + 2, 2);
            std::memcpy(p2 + i * 4, src + i * 8 + 4, 4);
        }
        std::memcpy(tr.data() + mth_off, tmp.data(), tmp.size());
    }

    uint32_t cls_cnt = rd_le32(data + 96), cls_off = rd_le32(data + 100);
    if (valid_span(cls_off, cls_cnt, 32)) {
        ByteVec tmp(static_cast<size_t>(cls_cnt) * 32);
        const uint8_t* src = tr.data() + cls_off;
        for (uint32_t i = 0; i < cls_cnt; ++i) {
            for (uint32_t f = 0; f < 8; ++f) {
                std::memcpy(tmp.data() + (static_cast<size_t>(f) * cls_cnt + i) * 4,
                            src + i * 32 + f * 4, 4);
            }
        }
        std::memcpy(tr.data() + cls_off, tmp.data(), tmp.size());
    }

    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;

    res.applied = true;
    res.fmt_id = FMT_DEX;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline bool decode_dex(const uint8_t* data, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (len != expected_orig || len < 112 || std::memcmp(data, "dex\n03", 6) != 0) return false;
    if (rd_le32(data + 36) != 0x70 || rd_le32(data + 32) != static_cast<uint32_t>(len)) return false;

    out.assign(data, data + len);
    auto valid_span = [&](uint32_t off, uint32_t count, uint64_t elem_sz) -> bool {
        return count > 0 && off >= 0x70 &&
               static_cast<uint64_t>(off) + static_cast<uint64_t>(count) * elem_sz <= len;
    };

    uint32_t cls_cnt = rd_le32(out.data() + 96), cls_off = rd_le32(out.data() + 100);
    if (valid_span(cls_off, cls_cnt, 32)) {
        ByteVec tmp(static_cast<size_t>(cls_cnt) * 32);
        const uint8_t* src = out.data() + cls_off;
        for (uint32_t i = 0; i < cls_cnt; ++i) {
            for (uint32_t f = 0; f < 8; ++f) {
                std::memcpy(tmp.data() + i * 32 + f * 4,
                            src + (static_cast<size_t>(f) * cls_cnt + i) * 4, 4);
            }
        }
        std::memcpy(out.data() + cls_off, tmp.data(), tmp.size());
    }

    uint32_t mth_cnt = rd_le32(out.data() + 88), mth_off = rd_le32(out.data() + 92);
    if (valid_span(mth_off, mth_cnt, 8)) {
        ByteVec tmp(static_cast<size_t>(mth_cnt) * 8);
        const uint8_t* p0 = out.data() + mth_off;
        const uint8_t* p1 = p0 + static_cast<size_t>(mth_cnt) * 2;
        const uint8_t* p2 = p0 + static_cast<size_t>(mth_cnt) * 4;
        uint16_t acc_cls = 0;
        for (uint32_t i = 0; i < mth_cnt; ++i) {
            acc_cls = static_cast<uint16_t>(acc_cls + rd_le16(p0 + i * 2));
            std::memcpy(tmp.data() + i * 8 + 0, &acc_cls, 2);
            std::memcpy(tmp.data() + i * 8 + 2, p1 + i * 2, 2);
            std::memcpy(tmp.data() + i * 8 + 4, p2 + i * 4, 4);
        }
        std::memcpy(out.data() + mth_off, tmp.data(), tmp.size());
    }

    uint32_t fld_cnt = rd_le32(out.data() + 80), fld_off = rd_le32(out.data() + 84);
    if (valid_span(fld_off, fld_cnt, 8)) {
        ByteVec tmp(static_cast<size_t>(fld_cnt) * 8);
        const uint8_t* p0 = out.data() + fld_off;
        const uint8_t* p1 = p0 + static_cast<size_t>(fld_cnt) * 2;
        const uint8_t* p2 = p0 + static_cast<size_t>(fld_cnt) * 4;
        uint16_t acc_cls = 0;
        for (uint32_t i = 0; i < fld_cnt; ++i) {
            acc_cls = static_cast<uint16_t>(acc_cls + rd_le16(p0 + i * 2));
            std::memcpy(tmp.data() + i * 8 + 0, &acc_cls, 2);
            std::memcpy(tmp.data() + i * 8 + 2, p1 + i * 2, 2);
            std::memcpy(tmp.data() + i * 8 + 4, p2 + i * 4, 4);
        }
        std::memcpy(out.data() + fld_off, tmp.data(), tmp.size());
    }

    uint32_t proto_cnt = rd_le32(out.data() + 72), proto_off = rd_le32(out.data() + 76);
    if (valid_span(proto_off, proto_cnt, 12)) {
        ByteVec tmp(static_cast<size_t>(proto_cnt) * 12);
        const uint8_t* src = out.data() + proto_off;
        for (uint32_t i = 0; i < proto_cnt; ++i) {
            std::memcpy(tmp.data() + i * 12 + 0, src + (0 * proto_cnt + i) * 4, 4);
            std::memcpy(tmp.data() + i * 12 + 4, src + (1 * proto_cnt + i) * 4, 4);
            std::memcpy(tmp.data() + i * 12 + 8, src + (2 * proto_cnt + i) * 4, 4);
        }
        std::memcpy(out.data() + proto_off, tmp.data(), tmp.size());
    }

    uint32_t type_cnt = rd_le32(out.data() + 64), type_off = rd_le32(out.data() + 68);
    if (valid_span(type_off, type_cnt, 4)) dex_delta_u32_decode(out.data() + type_off, type_cnt);

    uint32_t str_cnt = rd_le32(out.data() + 56), str_off = rd_le32(out.data() + 60);
    if (valid_span(str_off, str_cnt, 4)) dex_delta_u32_decode(out.data() + str_off, str_cnt);

    return true;
}

// ============================================================================
// 13. TrueType / OpenType Font Transform (FMT_TTF_FONT)
// ============================================================================
inline void wr_be16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
inline void wr_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

inline SfpResult encode_ttf_font(const uint8_t* data, size_t len) {
    if (!data || len < 1024) return SfpResult{};
    uint32_t sfnt_ver = rd_be32(data);
    if (sfnt_ver != 0x00010000u && sfnt_ver != 0x4F54544Fu) return SfpResult{};
    uint16_t num_tables = rd_be16(data + 4);
    if (num_tables < 4 || num_tables > 64) return SfpResult{};
    size_t dir_end = 12 + static_cast<size_t>(num_tables) * 16;
    if (dir_end > len) return SfpResult{};

    int16_t index_to_loc_fmt = -1;
    uint32_t loca_off = 0, loca_len = 0;
    uint32_t hmtx_off = 0, hmtx_len = 0;
    uint32_t vmtx_off = 0, vmtx_len = 0;

    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* rec = data + 12 + static_cast<size_t>(i) * 16;
        uint32_t off = rd_be32(rec + 8);
        uint32_t tlen = rd_be32(rec + 12);
        if (static_cast<uint64_t>(off) + tlen > len) return SfpResult{};
        if (std::memcmp(rec, "head", 4) == 0 && tlen >= 54) {
            index_to_loc_fmt = static_cast<int16_t>(rd_be16(data + off + 50));
        } else if (std::memcmp(rec, "loca", 4) == 0 && off >= dir_end) {
            loca_off = off; loca_len = tlen;
        } else if (std::memcmp(rec, "hmtx", 4) == 0 && off >= dir_end) {
            hmtx_off = off; hmtx_len = tlen;
        } else if (std::memcmp(rec, "vmtx", 4) == 0 && off >= dir_end) {
            vmtx_off = off; vmtx_len = tlen;
        }
    }

    bool can_loca = (loca_len >= 8) &&
                    ((index_to_loc_fmt == 0 && (loca_len % 2) == 0) ||
                     (index_to_loc_fmt == 1 && (loca_len % 4) == 0));
    bool can_hmtx = (hmtx_len >= 16);
    bool can_vmtx = (vmtx_len >= 16);
    if (!can_loca && !can_hmtx && !can_vmtx) return SfpResult{};

    ByteVec tr(data, data + len);

    if (can_loca) {
        uint8_t* p = tr.data() + loca_off;
        if (index_to_loc_fmt == 0) {
            size_t n = loca_len / 2;
            uint16_t prev = 0;
            for (size_t i = 0; i < n; ++i) {
                uint16_t v = rd_be16(p + i * 2);
                wr_be16(p + i * 2, static_cast<uint16_t>(v - prev));
                prev = v;
            }
        } else {
            size_t n = loca_len / 4;
            uint32_t prev = 0;
            for (size_t i = 0; i < n; ++i) {
                uint32_t v = rd_be32(p + i * 4);
                wr_be32(p + i * 4, v - prev);
                prev = v;
            }
        }
    }

    auto deinterleave_mtx = [&](uint32_t off, uint32_t tlen) {
        size_t n = tlen / 4;
        ByteVec tmp(n * 4);
        const uint8_t* src = data + off;
        uint8_t* adv = tmp.data();
        uint8_t* lsb = tmp.data() + n * 2;
        for (size_t i = 0; i < n; ++i) {
            adv[i * 2]     = src[i * 4];
            adv[i * 2 + 1] = src[i * 4 + 1];
            lsb[i * 2]     = src[i * 4 + 2];
            lsb[i * 2 + 1] = src[i * 4 + 3];
        }
        std::memcpy(tr.data() + off, tmp.data(), n * 4);
    };

    if (can_hmtx) deinterleave_mtx(hmtx_off, hmtx_len);
    if (can_vmtx) deinterleave_mtx(vmtx_off, vmtx_len);

    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) {
        ByteVec orig_tbls, tr_tbls;
        if (can_loca) {
            orig_tbls.insert(orig_tbls.end(), data + loca_off, data + loca_off + loca_len);
            tr_tbls.insert(tr_tbls.end(), tr.data() + loca_off, tr.data() + loca_off + loca_len);
        }
        if (can_hmtx) {
            orig_tbls.insert(orig_tbls.end(), data + hmtx_off, data + hmtx_off + hmtx_len);
            tr_tbls.insert(tr_tbls.end(), tr.data() + hmtx_off, tr.data() + hmtx_off + hmtx_len);
        }
        if (can_vmtx) {
            orig_tbls.insert(orig_tbls.end(), data + vmtx_off, data + vmtx_off + vmtx_len);
            tr_tbls.insert(tr_tbls.end(), tr.data() + vmtx_off, tr.data() + vmtx_off + vmtx_len);
        }
        if (orig_tbls.size() < 256 || !probe_prefers_transform(orig_tbls.data(), orig_tbls.size(), tr_tbls.data(), tr_tbls.size(), false)) {
            return SfpResult{};
        }
    }

    SfpResult res;
    res.applied = true;
    res.fmt_id = FMT_TTF_FONT;
    res.inner_codec = 1;
    res.data = std::move(tr);
    return res;
}

inline bool decode_ttf_font(const uint8_t* data, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (!data || len < 1024 || len != expected_orig) return false;
    uint32_t sfnt_ver = rd_be32(data);
    if (sfnt_ver != 0x00010000u && sfnt_ver != 0x4F54544Fu) return false;
    uint16_t num_tables = rd_be16(data + 4);
    if (num_tables < 4 || num_tables > 64) return false;
    size_t dir_end = 12 + static_cast<size_t>(num_tables) * 16;
    if (dir_end > len) return false;

    int16_t index_to_loc_fmt = -1;
    uint32_t loca_off = 0, loca_len = 0;
    uint32_t hmtx_off = 0, hmtx_len = 0;
    uint32_t vmtx_off = 0, vmtx_len = 0;

    for (uint16_t i = 0; i < num_tables; ++i) {
        const uint8_t* rec = data + 12 + static_cast<size_t>(i) * 16;
        uint32_t off = rd_be32(rec + 8);
        uint32_t tlen = rd_be32(rec + 12);
        if (static_cast<uint64_t>(off) + tlen > len) return false;
        if (std::memcmp(rec, "head", 4) == 0 && tlen >= 54) {
            index_to_loc_fmt = static_cast<int16_t>(rd_be16(data + off + 50));
        } else if (std::memcmp(rec, "loca", 4) == 0 && off >= dir_end) {
            loca_off = off; loca_len = tlen;
        } else if (std::memcmp(rec, "hmtx", 4) == 0 && off >= dir_end) {
            hmtx_off = off; hmtx_len = tlen;
        } else if (std::memcmp(rec, "vmtx", 4) == 0 && off >= dir_end) {
            vmtx_off = off; vmtx_len = tlen;
        }
    }

    out.assign(data, data + len);

    bool can_loca = (loca_len >= 8) &&
                    ((index_to_loc_fmt == 0 && (loca_len % 2) == 0) ||
                     (index_to_loc_fmt == 1 && (loca_len % 4) == 0));
    if (can_loca) {
        uint8_t* p = out.data() + loca_off;
        if (index_to_loc_fmt == 0) {
            size_t n = loca_len / 2;
            uint16_t acc = 0;
            for (size_t i = 0; i < n; ++i) {
                acc = static_cast<uint16_t>(acc + rd_be16(p + i * 2));
                wr_be16(p + i * 2, acc);
            }
        } else {
            size_t n = loca_len / 4;
            uint32_t acc = 0;
            for (size_t i = 0; i < n; ++i) {
                acc += rd_be32(p + i * 4);
                wr_be32(p + i * 4, acc);
            }
        }
    }

    auto reinterleave_mtx = [&](uint32_t off, uint32_t tlen) {
        size_t n = tlen / 4;
        ByteVec tmp(n * 4);
        const uint8_t* adv = data + off;
        const uint8_t* lsb = data + off + n * 2;
        uint8_t* dst = tmp.data();
        for (size_t i = 0; i < n; ++i) {
            dst[i * 4]     = adv[i * 2];
            dst[i * 4 + 1] = adv[i * 2 + 1];
            dst[i * 4 + 2] = lsb[i * 2];
            dst[i * 4 + 3] = lsb[i * 2 + 1];
        }
        std::memcpy(out.data() + off, tmp.data(), n * 4);
    };

    if (hmtx_len >= 16) reinterleave_mtx(hmtx_off, hmtx_len);
    if (vmtx_len >= 16) reinterleave_mtx(vmtx_off, vmtx_len);

    return true;
}

// ============================================================================
// 14. 3D Mesh Binary STL Plane Separation (FMT_MESH_3D)
// ============================================================================
inline bool encode_mesh_3d(const uint8_t* data, size_t len, SfpResult& res) {
    if (!data || len < 84 + 256 * 50) return false;
    uint32_t tri_count = rd_le32(data + 80);
    if (84ULL + static_cast<uint64_t>(tri_count) * 50ULL != len) return false;
    res.data.resize(1 + len);
    uint8_t* dst = res.data.data();
    dst[0] = 1; // mode 1: binary STL
    std::memcpy(dst + 1, data, 84);
    uint8_t* planes = dst + 85;
    size_t tc = tri_count;
    uint8_t* attr_dst = planes + tc * 48;
    const uint8_t* tris = data + 84;
    if (!prism::gpu::PrismGpu::instance().stl_enc(tris, planes, tc)) {
        for (size_t t = 0; t < tc; ++t) {
            const uint8_t* tri = tris + t * 50;
            for (size_t p = 0; p < 48; ++p) planes[p * tc + t] = tri[p];
            attr_dst[t * 2]     = tri[48];
            attr_dst[t * 2 + 1] = tri[49];
        }
    }
    res.fmt_id = FMT_MESH_3D;
    res.inner_codec = 5;
    res.applied = true;
    return true;
}

inline bool decode_mesh_3d(const uint8_t* data, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (!data || len < 85 || data[0] != 1) return false;
    uint32_t tri_count = rd_le32(data + 81);
    uint64_t orig_sz = 84ULL + static_cast<uint64_t>(tri_count) * 50ULL;
    if (len != 1ULL + orig_sz || orig_sz != expected_orig) return false;
    out.resize(static_cast<size_t>(orig_sz));
    std::memcpy(out.data(), data + 1, 84);
    const uint8_t* planes = data + 85;
    size_t tc = tri_count;
    const uint8_t* attr_src = planes + tc * 48;
    uint8_t* tris = out.data() + 84;
    if (!prism::gpu::PrismGpu::instance().stl_dec(planes, tris, tc)) {
        constexpr size_t TILE = 64;
        alignas(16) uint8_t tile[TILE][48];
        for (size_t t0 = 0; t0 < tc; t0 += TILE) {
            size_t cnt = std::min<size_t>(TILE, tc - t0);
            for (size_t p = 0; p < 48; ++p) {
                const uint8_t* src_p = planes + p * tc + t0;
                for (size_t j = 0; j < cnt; ++j) tile[j][p] = src_p[j];
            }
            for (size_t j = 0; j < cnt; ++j) {
                size_t t = t0 + j;
                uint8_t* tri = tris + t * 50;
                std::memcpy(tri, tile[j], 48);
                tri[48] = attr_src[t * 2];
                tri[49] = attr_src[t * 2 + 1];
            }
        }
    }
    return true;
}

// ============================================================================
// 15. JS SourceMap Split (FMT_SOURCEMAP) - 100% Bit-Exact
// ============================================================================
inline SfpResult encode_sourcemap(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 16384) return res;
    size_t start = 0;
    while (start < len && (data[start] == ' ' || data[start] == '\t' || data[start] == '\r' || data[start] == '\n')) ++start;
    if (start >= len || data[start] != '{') return res;

    // Fast header signature check
    size_t hdr_lim = std::min<size_t>(len, 4096);
    std::string_view hdr_sv(reinterpret_cast<const char*>(data + start), hdr_lim - start);
    bool has_ver3 = (hdr_sv.find("\"version\":3") != std::string_view::npos) ||
                    (hdr_sv.find("\"version\": 3") != std::string_view::npos);
    if (!has_ver3) return res;
    static const char kMappingsKey[] = "\"mappings\"";
    if (std::search(data, data + len, kMappingsKey, kMappingsKey + sizeof(kMappingsKey) - 1) == data + len) return res;

    struct Span {
        uint64_t orig_off;
        uint32_t orig_len;
        uint8_t kind; // 0 = mappings, 1 = sourcesContent
    };
    std::vector<Span> spans;

    auto skip_ws = [&](size_t& p) {
        while (p < len && (data[p] == ' ' || data[p] == '\t' || data[p] == '\r' || data[p] == '\n')) ++p;
    };
    auto scan_json_str = [&](size_t& p, size_t& out_cstart, size_t& out_cend) -> bool {
        if (p >= len || data[p] != '"') return false;
        ++p;
        out_cstart = p;
        while (p < len) {
            uint8_t c = data[p];
            if (c == '\\') {
                p += 2;
                if (p > len) return false;
                continue;
            }
            if (c == '"') {
                out_cend = p;
                ++p;
                return true;
            }
            ++p;
        }
        return false;
    };

    size_t pos = start;
    int brace_depth = 0;
    int bracket_depth = 0;
    bool in_top_src_arr = false;
    int src_arr_depth = 0;
    bool expect_key = false;

    while (pos < len) {
        uint8_t c = data[pos];
        if (c == '"') {
            size_t cs = 0, ce = 0;
            if (!scan_json_str(pos, cs, ce)) return res;
            if (in_top_src_arr && bracket_depth == src_arr_depth && brace_depth == 1) {
                size_t slen = ce - cs;
                if (slen >= 16 && slen <= 0xFFFFFFFFULL) {
                    spans.push_back(Span{static_cast<uint64_t>(cs), static_cast<uint32_t>(slen), 1});
                }
            } else if (expect_key && brace_depth == 1 && bracket_depth == 0) {
                size_t klen = ce - cs;
                std::string_view key(reinterpret_cast<const char*>(data + cs), klen);
                skip_ws(pos);
                if (pos < len && data[pos] == ':') {
                    ++pos;
                    skip_ws(pos);
                    if (key == "mappings" && pos < len && data[pos] == '"') {
                        size_t ms = 0, me = 0;
                        if (!scan_json_str(pos, ms, me)) return res;
                        size_t mlen = me - ms;
                        if (mlen >= 16 && mlen <= 0xFFFFFFFFULL) {
                            spans.push_back(Span{static_cast<uint64_t>(ms), static_cast<uint32_t>(mlen), 0});
                        }
                    } else if (key == "sourcesContent" && pos < len && data[pos] == '[') {
                        ++pos;
                        ++bracket_depth;
                        in_top_src_arr = true;
                        src_arr_depth = bracket_depth;
                    }
                }
                expect_key = false;
            }
            continue;
        }
        if (c == '{') {
            ++brace_depth;
            if (brace_depth == 1 && bracket_depth == 0) expect_key = true;
        } else if (c == '}') {
            if (brace_depth <= 0) break;
            --brace_depth;
            expect_key = false;
        } else if (c == '[') {
            ++bracket_depth;
        } else if (c == ']') {
            if (in_top_src_arr && bracket_depth == src_arr_depth) {
                in_top_src_arr = false;
            }
            if (bracket_depth > 0) --bracket_depth;
        } else if (c == ',' && brace_depth == 1 && bracket_depth == 0) {
            expect_key = true;
        }
        ++pos;
    }

    if (spans.empty()) return res;
    std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) {
        return a.orig_off < b.orig_off;
    });

    uint64_t map_len = 0, src_len = 0, total_ext = 0;
    uint64_t prev_end = 0;
    for (const auto& sp : spans) {
        if (sp.orig_off < prev_end || sp.orig_off + sp.orig_len > len) return res;
        prev_end = sp.orig_off + sp.orig_len;
        total_ext += sp.orig_len;
        if (sp.kind == 0) map_len += sp.orig_len;
        else src_len += sp.orig_len;
    }
    if (total_ext < 4096) return res;

    uint64_t skel_len = len - total_ext;
    ByteVec tr;
    tr.reserve(1 + 4 + 24 + spans.size() * 13 + len);
    tr.push_back(1); // version
    wr_le32(tr, static_cast<uint32_t>(spans.size()));
    wr_le64(tr, skel_len);
    wr_le64(tr, map_len);
    wr_le64(tr, src_len);

    // Descriptor table: (skel_off, orig_len, kind)
    uint64_t cur_orig = 0;
    uint64_t cur_skel = 0;
    for (const auto& sp : spans) {
        cur_skel += (sp.orig_off - cur_orig);
        wr_le64(tr, cur_skel);
        wr_le32(tr, sp.orig_len);
        tr.push_back(sp.kind);
        cur_orig = sp.orig_off + sp.orig_len;
    }

    // Skeleton
    cur_orig = 0;
    for (const auto& sp : spans) {
        if (sp.orig_off > cur_orig) {
            tr.insert(tr.end(), data + cur_orig, data + sp.orig_off);
        }
        cur_orig = sp.orig_off + sp.orig_len;
    }
    if (cur_orig < len) {
        tr.insert(tr.end(), data + cur_orig, data + len);
    }

    // Concatenated mappings stream
    for (const auto& sp : spans) {
        if (sp.kind == 0) {
            tr.insert(tr.end(), data + sp.orig_off, data + sp.orig_off + sp.orig_len);
        }
    }
    // Concatenated sourcesContent stream
    for (const auto& sp : spans) {
        if (sp.kind == 1) {
            tr.insert(tr.end(), data + sp.orig_off, data + sp.orig_off + sp.orig_len);
        }
    }

    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), true)) return res;
    res.applied = true;
    res.fmt_id = FMT_SOURCEMAP;
    res.inner_codec = 0; // BSC
    res.data = std::move(tr);
    return res;
}

inline bool decode_sourcemap(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (!src || len < 29 || src[0] != 1) return false;
    uint32_t n_spans = rd_le32(src + 1);
    uint64_t skel_len = rd_le64(src + 5);
    uint64_t map_len = rd_le64(src + 13);
    uint64_t src_len = rd_le64(src + 21);
    size_t tbl_off = 29;
    if (n_spans == 0 || n_spans > (len - tbl_off) / 13) return false;
    size_t data_off = tbl_off + static_cast<size_t>(n_spans) * 13;
    if (skel_len > len - data_off) return false;
    size_t map_off = data_off + static_cast<size_t>(skel_len);
    if (map_len > len - map_off) return false;
    size_t src_off = map_off + static_cast<size_t>(map_len);
    if (src_len != len - src_off) return false;
    if (skel_len + map_len + src_len != expected_orig) return false;

    const uint8_t* skel_ptr = src + data_off;
    const uint8_t* map_ptr = src + map_off;
    const uint8_t* src_ptr = src + src_off;
    uint64_t cur_skel = 0, cur_map = 0, cur_src = 0;

    out.clear();
    out.reserve(static_cast<size_t>(expected_orig));
    for (uint32_t i = 0; i < n_spans; ++i) {
        const uint8_t* d = src + tbl_off + static_cast<size_t>(i) * 13;
        uint64_t skel_pos = rd_le64(d);
        uint32_t slen = rd_le32(d + 8);
        uint8_t kind = d[12];
        if (skel_pos < cur_skel || skel_pos > skel_len) return false;
        if (skel_pos > cur_skel) {
            out.insert(out.end(), skel_ptr + cur_skel, skel_ptr + skel_pos);
            cur_skel = skel_pos;
        }
        if (kind == 0) {
            if (slen > map_len - cur_map) return false;
            out.insert(out.end(), map_ptr + cur_map, map_ptr + cur_map + slen);
            cur_map += slen;
        } else if (kind == 1) {
            if (slen > src_len - cur_src) return false;
            out.insert(out.end(), src_ptr + cur_src, src_ptr + cur_src + slen);
            cur_src += slen;
        } else {
            return false;
        }
    }
    if (cur_skel < skel_len) {
        out.insert(out.end(), skel_ptr + cur_skel, skel_ptr + skel_len);
    }
    return cur_map == map_len && cur_src == src_len && out.size() == expected_orig;
}

// ============================================================================
// 16. Native PE / DLL / EXE Section Split (FMT_PE_SPLIT) - 100% Bit-Exact
// ============================================================================
inline void pe_reloc_delta_encode(uint8_t* buf, size_t sz) {
    size_t pos = 0;
    while (pos + 8 <= sz) {
        uint32_t bsz = rd_le32(buf + pos + 4);
        if (bsz < 8 || (bsz & 1u) != 0 || pos + bsz > sz) break;
        uint16_t prev = 0;
        for (size_t off = pos + 8; off + 2 <= pos + bsz; off += 2) {
            uint16_t cur = rd_le16(buf + off);
            uint16_t diff = static_cast<uint16_t>(cur - prev);
            prev = cur;
            std::memcpy(buf + off, &diff, 2);
        }
        pos += bsz;
    }
}

inline void pe_reloc_delta_decode(uint8_t* buf, size_t sz) {
    size_t pos = 0;
    while (pos + 8 <= sz) {
        uint32_t bsz = rd_le32(buf + pos + 4);
        if (bsz < 8 || (bsz & 1u) != 0 || pos + bsz > sz) break;
        uint16_t acc = 0;
        for (size_t off = pos + 8; off + 2 <= pos + bsz; off += 2) {
            uint16_t diff = rd_le16(buf + off);
            acc = static_cast<uint16_t>(acc + diff);
            std::memcpy(buf + off, &acc, 2);
        }
        pos += bsz;
    }
}

inline SfpResult encode_pe_split(const uint8_t* data, size_t len, bool vs_bcj) {
    SfpResult res;
    if (!data || len < 32768 || data[0] != 'M' || data[1] != 'Z') return res;
    uint32_t e_lfanew = rd_le32(data + 0x3C);
    if (e_lfanew < 0x40 || static_cast<uint64_t>(e_lfanew) + 24ULL > len) return res;
    if (std::memcmp(data + e_lfanew, "PE\0\0", 4) != 0) return res;

    size_t coff = static_cast<size_t>(e_lfanew) + 4;
    uint16_t machine = rd_le16(data + coff);
    uint16_t num_secs = rd_le16(data + coff + 2);
    uint16_t opt_sz = rd_le16(data + coff + 16);
    if (num_secs == 0 || num_secs > 96) return res;
    size_t opt = coff + 20;
    if (opt + opt_sz > len || opt_sz < 24) return res;

    uint16_t opt_magic = rd_le16(data + opt);
    size_t num_dirs_off = 0;
    size_t dirs_off = 0;
    if (opt_magic == 0x010B) { // PE32
        num_dirs_off = opt + 92;
        dirs_off = opt + 96;
    } else if (opt_magic == 0x020B) { // PE32+
        num_dirs_off = opt + 108;
        dirs_off = opt + 112;
    } else {
        return res;
    }
    if (num_dirs_off + 4 <= opt + opt_sz) {
        uint32_t n_dirs = rd_le32(data + num_dirs_off);
        if (n_dirs > 14 && dirs_off + 15ULL * 8ULL <= opt + opt_sz) {
            uint32_t clr_rva = rd_le32(data + dirs_off + 14 * 8);
            if (clr_rva != 0) return res; // Skip managed CLR/.NET assemblies
        }
    }

    size_t sec_tbl = opt + opt_sz;
    if (sec_tbl + static_cast<size_t>(num_secs) * 40ULL > len) return res;
    size_t hdr_end = sec_tbl + static_cast<size_t>(num_secs) * 40ULL;

    struct SecDesc {
        uint64_t raw_off;
        uint64_t raw_size;
        uint8_t kind; // 0=.text/exec, 1=.reloc, 2=.rdata, 3=.rsrc, 4=.data/other
    };
    std::vector<SecDesc> secs;
    secs.reserve(num_secs);
    for (uint16_t i = 0; i < num_secs; ++i) {
        const uint8_t* sh = data + sec_tbl + static_cast<size_t>(i) * 40ULL;
        uint32_t raw_size = rd_le32(sh + 16);
        uint32_t raw_off = rd_le32(sh + 20);
        uint32_t chars = rd_le32(sh + 36);
        if (raw_size == 0 || raw_off < hdr_end || static_cast<uint64_t>(raw_off) + raw_size > len) continue;
        uint8_t kind = 4;
        if ((chars & 0x20000000u) != 0 || std::memcmp(sh, ".text", 5) == 0) {
            kind = 0;
        } else if (std::memcmp(sh, ".reloc", 6) == 0) {
            kind = 1;
        } else if (std::memcmp(sh, ".rdata", 6) == 0 || std::memcmp(sh, ".rodata", 7) == 0) {
            kind = 2;
        } else if (std::memcmp(sh, ".rsrc", 5) == 0) {
            kind = 3;
        }
        secs.push_back(SecDesc{raw_off, raw_size, kind});
    }
    if (secs.empty()) return res;

    std::sort(secs.begin(), secs.end(), [](const SecDesc& a, const SecDesc& b) {
        return a.raw_off < b.raw_off;
    });
    // Drop any overlapping sections cleanly
    std::vector<SecDesc> clean_secs;
    clean_secs.reserve(secs.size());
    uint64_t prev_end = hdr_end;
    for (const auto& s : secs) {
        if (s.raw_off >= prev_end) {
            clean_secs.push_back(s);
            prev_end = s.raw_off + s.raw_size;
        }
    }
    if (clean_secs.empty()) return res;

    const bool is_x86_or_x64 = (machine == 0x014Cu || machine == 0x8664u);
    if (vs_bcj && is_x86_or_x64) {
        uint64_t code_bytes = 0;
        for (const auto& s : clean_secs) {
            if (s.kind == 0) code_bytes += s.raw_size;
        }
        if (code_bytes * 100ULL >= static_cast<uint64_t>(len) * 60ULL) {
            return res;
        }
    }
    uint8_t flags = is_x86_or_x64 ? 1u : 0u;

    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : clean_secs) {
        if (s.raw_off > cur) {
            verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        }
        ByteVec& st = streams[s.kind];
        size_t old_sz = st.size();
        st.insert(st.end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        if (s.kind == 0 && (flags & 1u) && s.raw_size >= 16) {
            UInt32 bcj_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
            z7_BranchConvSt_X86_Enc(st.data() + old_sz, static_cast<SizeT>(s.raw_size), 0, &bcj_state);
        } else if (s.kind == 1 && s.raw_size >= 8) {
            pe_reloc_delta_encode(st.data() + old_sz, static_cast<size_t>(s.raw_size));
        }
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) {
        verbatim.insert(verbatim.end(), data + cur, data + len);
    }

    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + clean_secs.size() * 17 + len);
    tr.push_back(1); // version
    tr.push_back(flags);
    wr_le32(tr, static_cast<uint32_t>(clean_secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : clean_secs) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) {
        tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    }

    if (!vs_bcj) {
        if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    } else {
        if (tr.size() > len * 2ULL) return res;
        constexpr size_t SL = 65536;
        size_t bcj_raw_c = 0;
        size_t raw_sample_len = std::min<size_t>(len, SL * 3);
        if (is_x86_or_x64) {
            ByteVec sample;
            if (len <= SL * 3) {
                sample.assign(data, data + len);
                if (sample.size() >= 16) {
                    UInt32 bcj_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
                    z7_BranchConvSt_X86_Enc(sample.data(), static_cast<SizeT>(sample.size()), 0, &bcj_state);
                }
            } else {
                sample.resize(SL * 3);
                const size_t offs[3] = { len * 15 / 100, len * 50 / 100, len * 85 / 100 };
                for (int s = 0; s < 3; ++s) {
                    size_t so = std::min(offs[s], len - SL);
                    std::memcpy(sample.data() + s * SL, data + so, SL);
                    UInt32 bcj_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
                    z7_BranchConvSt_X86_Enc(sample.data() + s * SL, static_cast<SizeT>(SL), 0, &bcj_state);
                }
            }
            bcj_raw_c = fast_probe_comp_size(sample.data(), sample.size(), false);
        } else {
            bcj_raw_c = fast_probe_comp_size(data, len, false);
        }
        size_t tr_c = fast_probe_comp_size(tr.data(), tr.size(), false);
        size_t tr_sample_len = std::min<size_t>(tr.size(), SL * 3);
        double raw_est = (static_cast<double>(bcj_raw_c) / static_cast<double>(raw_sample_len)) * static_cast<double>(len);
        double tr_est = (static_cast<double>(tr_c) / static_cast<double>(tr_sample_len)) * static_cast<double>(tr.size());
        if (!(tr_est < raw_est * 0.96)) return res;
    }
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5; // LZMA2
    res.data = std::move(tr);
    return res;
}

inline bool decode_pe_split(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (!src || len < 54 || src[0] != 1) return false;
    uint8_t flags = src[1];
    uint32_t n_secs = rd_le32(src + 2);
    uint64_t verb_len = rd_le64(src + 6);
    uint64_t slens[5];
    uint64_t total_body = verb_len;
    for (int k = 0; k < 5; ++k) {
        slens[k] = rd_le64(src + 14 + k * 8);
        if (slens[k] > expected_orig || total_body > expected_orig - slens[k]) return false;
        total_body += slens[k];
    }
    if (total_body != expected_orig) return false;

    size_t tbl_off = 54;
    if (n_secs == 0 || n_secs > (len - tbl_off) / 17) return false;
    size_t verb_off = tbl_off + static_cast<size_t>(n_secs) * 17;
    if (len - verb_off != total_body) return false;

    uint64_t soff[5];
    soff[0] = verb_off + verb_len;
    for (int k = 1; k < 5; ++k) soff[k] = soff[k - 1] + slens[k - 1];
    uint64_t spos[5] = {0, 0, 0, 0, 0};
    uint64_t vpos = 0;
    uint64_t cur_out = 0;

    out.resize(static_cast<size_t>(expected_orig));
    uint8_t* wp = out.data();
    const uint8_t* verb_ptr = src + verb_off;
    for (uint32_t i = 0; i < n_secs; ++i) {
        const uint8_t* d = src + tbl_off + static_cast<size_t>(i) * 17;
        uint64_t raw_off = rd_le64(d);
        uint64_t raw_size = rd_le64(d + 8);
        uint8_t kind = d[16];
        if (kind >= 5 || raw_off < cur_out || raw_off > expected_orig || raw_size > expected_orig - raw_off) return false;
        uint64_t gap = raw_off - cur_out;
        if (gap > verb_len - vpos) return false;
        if (gap > 0) {
            std::memcpy(wp, verb_ptr + vpos, static_cast<size_t>(gap));
            wp += gap;
            vpos += gap;
        }
        if (raw_size > slens[kind] - spos[kind]) return false;
        uint8_t* sec_dst = wp;
        const uint8_t* sp = src + soff[kind] + spos[kind];
        if (raw_size > 0) {
            std::memcpy(wp, sp, static_cast<size_t>(raw_size));
            wp += raw_size;
        }
        spos[kind] += raw_size;
        if (kind == 0 && (flags & 1u) && raw_size >= 16) {
            UInt32 bcj_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
            z7_BranchConvSt_X86_Dec(sec_dst, static_cast<SizeT>(raw_size), 0, &bcj_state);
        } else if (kind == 1 && raw_size >= 8) {
            pe_reloc_delta_decode(sec_dst, static_cast<size_t>(raw_size));
        }
        cur_out = raw_off + raw_size;
    }
    uint64_t tail = verb_len - vpos;
    if (tail > 0) {
        std::memcpy(wp, verb_ptr + vpos, static_cast<size_t>(tail));
        wp += tail;
        vpos += tail;
    }
    for (int k = 0; k < 5; ++k) {
        if (spos[k] != slens[k]) return false;
    }
    return vpos == verb_len && static_cast<uint64_t>(wp - out.data()) == expected_orig;
}

inline SfpResult encode_elf_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 32768 || data[0] != 0x7F || data[1] != 'E' || data[2] != 'L' || data[3] != 'F') return res;
    if (data[4] != 2 || data[5] != 1) return res; // ELF64, little-endian only
    uint16_t e_machine = rd_le16(data + 18);
    uint64_t e_shoff = rd_le64(data + 40);
    uint16_t e_shentsize = rd_le16(data + 58);
    uint16_t e_shnum = rd_le16(data + 60);
    if (e_shentsize != 64 || e_shnum == 0 || e_shnum > 512) return res;
    if (e_shoff < 64 || e_shoff > len || static_cast<uint64_t>(e_shnum) * 64ULL > len - e_shoff) return res;

    struct SecDesc {
        uint64_t raw_off;
        uint64_t raw_size;
        uint8_t kind; // 0=exec (BCJ if x86_64), 2=rodata/rela, 3=symtab/strtab, 4=other (never 1 to skip PE reloc delta)
    };
    std::vector<SecDesc> secs;
    secs.reserve(e_shnum);
    for (uint16_t i = 0; i < e_shnum; ++i) {
        const uint8_t* sh = data + e_shoff + static_cast<size_t>(i) * 64ULL;
        uint32_t sh_type = rd_le32(sh + 4);
        uint64_t sh_flags = rd_le64(sh + 8);
        uint64_t sh_offset = rd_le64(sh + 24);
        uint64_t sh_size = rd_le64(sh + 32);
        if (sh_type == 0 || sh_type == 8 || sh_size == 0) continue; // SHT_NULL / SHT_NOBITS
        if (sh_offset < 64 || sh_offset > len || sh_size > len - sh_offset) continue;
        uint8_t kind = 4;
        if ((sh_flags & 0x4ULL) != 0) { // SHF_EXECINSTR
            kind = 0;
        } else if (sh_type == 4 || sh_type == 9 || ((sh_flags & 0x2ULL) != 0 && (sh_flags & 0x1ULL) == 0)) {
            // SHT_RELA / SHT_REL / alloc+!write (.rodata)
            kind = 2;
        } else if (sh_type == 2 || sh_type == 3 || sh_type == 11) {
            // SHT_SYMTAB / SHT_STRTAB / SHT_DYNSYM
            kind = 3;
        }
        secs.push_back(SecDesc{sh_offset, sh_size, kind});
    }
    if (secs.empty()) return res;
    std::sort(secs.begin(), secs.end(), [](const SecDesc& a, const SecDesc& b) {
        return a.raw_off < b.raw_off;
    });
    std::vector<SecDesc> clean_secs;
    clean_secs.reserve(secs.size());
    uint64_t prev_end = 0;
    for (const auto& s : secs) {
        if (s.raw_off >= prev_end) {
            clean_secs.push_back(s);
            prev_end = s.raw_off + s.raw_size;
        }
    }
    if (clean_secs.empty()) return res;

    const bool is_x64 = (e_machine == 62);
    uint8_t flags = is_x64 ? 1u : 0u;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : clean_secs) {
        if (s.raw_off > cur) {
            verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        }
        ByteVec& st = streams[s.kind];
        size_t old_sz = st.size();
        st.insert(st.end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        if (s.kind == 0 && (flags & 1u) && s.raw_size >= 16) {
            UInt32 bcj_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
            z7_BranchConvSt_X86_Enc(st.data() + old_sz, static_cast<SizeT>(s.raw_size), 0, &bcj_state);
        }
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) {
        verbatim.insert(verbatim.end(), data + cur, data + len);
    }

    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + clean_secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(flags);
    wr_le32(tr, static_cast<uint32_t>(clean_secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : clean_secs) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) {
        tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    }
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT; // Reuses decode_pe_split verbatim (0 new decoder code)
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_macho64_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 32768 || rd_le32(data) != 0xFEEDFACFu) return res;
    uint32_t cputype = rd_le32(data + 4);
    uint32_t ncmds = rd_le32(data + 16);
    uint32_t sizeofcmds = rd_le32(data + 20);
    if (ncmds == 0 || ncmds > 512 || sizeofcmds > len - 32) return res;

    struct SecDesc {
        uint64_t raw_off;
        uint64_t raw_size;
        uint8_t kind; // never 1 (PE reloc delta)
    };
    std::vector<SecDesc> secs;
    size_t off = 32;
    const size_t cmds_end = 32 + static_cast<size_t>(sizeofcmds);
    for (uint32_t ci = 0; ci < ncmds && off + 8 <= cmds_end; ++ci) {
        uint32_t cmd = rd_le32(data + off);
        uint32_t cmdsize = rd_le32(data + off + 4);
        if (cmdsize < 8 || cmdsize > cmds_end - off) return res;
        const uint8_t* cp = data + off;
        if (cmd == 0x19u && cmdsize >= 72) { // LC_SEGMENT_64
            uint32_t nsects = rd_le32(cp + 64);
            if (nsects <= 512 && 72ULL + static_cast<uint64_t>(nsects) * 80ULL <= cmdsize) {
                for (uint32_t si = 0; si < nsects; ++si) {
                    const uint8_t* s = cp + 72 + static_cast<size_t>(si) * 80ULL;
                    uint64_t sect_size = rd_le64(s + 40);
                    uint32_t sect_off = rd_le32(s + 48);
                    uint32_t s_flags = rd_le32(s + 64);
                    uint32_t stype = s_flags & 0xFFu;
                    if (stype == 0x1u || stype == 0xCu || stype == 0xDu || sect_size == 0) continue;
                    if (sect_off < 32 || sect_off > len || sect_size > len - sect_off) continue;
                    uint8_t kind = 4;
                    if ((s_flags & 0x80000400u) != 0 ||
                        (std::memcmp(s + 16, "__TEXT", 6) == 0 && std::memcmp(s, "__text", 6) == 0)) {
                        kind = 0;
                    } else if (std::memcmp(s + 16, "__TEXT", 6) == 0) {
                        kind = 2;
                    }
                    secs.push_back(SecDesc{sect_off, sect_size, kind});
                }
            }
        } else if (cmd == 0x02u && cmdsize >= 24) { // LC_SYMTAB
            uint32_t symoff = rd_le32(cp + 8);
            uint32_t nsyms = rd_le32(cp + 12);
            uint32_t stroff = rd_le32(cp + 16);
            uint32_t strsize = rd_le32(cp + 20);
            uint64_t symsz = static_cast<uint64_t>(nsyms) * 16ULL;
            if (symsz > 0 && symoff >= 32 && symoff <= len && symsz <= len - symoff) {
                secs.push_back(SecDesc{symoff, symsz, 3});
            }
            if (strsize > 0 && stroff >= 32 && stroff <= len && strsize <= len - stroff) {
                secs.push_back(SecDesc{stroff, strsize, 3});
            }
        }
        off += cmdsize;
    }
    if (secs.empty()) return res;
    std::sort(secs.begin(), secs.end(), [](const SecDesc& a, const SecDesc& b) {
        return a.raw_off < b.raw_off;
    });
    std::vector<SecDesc> clean_secs;
    clean_secs.reserve(secs.size());
    uint64_t prev_end = 0;
    for (const auto& s : secs) {
        if (s.raw_off >= prev_end) {
            clean_secs.push_back(s);
            prev_end = s.raw_off + s.raw_size;
        }
    }
    if (clean_secs.empty()) return res;
    const bool is_x64 = (cputype == 0x01000007u);
    uint8_t flags = is_x64 ? 1u : 0u;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : clean_secs) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        ByteVec& st = streams[s.kind];
        size_t old_sz = st.size();
        st.insert(st.end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        if (s.kind == 0 && (flags & 1u) && s.raw_size >= 16) {
            UInt32 bcj_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
            z7_BranchConvSt_X86_Enc(st.data() + old_sz, static_cast<SizeT>(s.raw_size), 0, &bcj_state);
        }
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + clean_secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(flags);
    wr_le32(tr, static_cast<uint32_t>(clean_secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : clean_secs) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_wasm_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096 || std::memcmp(data, "\x00asm\x01\x00\x00\x00", 8) != 0) return res;
    struct SecDesc {
        uint64_t raw_off;
        uint64_t raw_size;
        uint8_t kind; // never 1 (PE reloc delta); flags=0 (no x86 BCJ)
    };
    std::vector<SecDesc> secs;
    size_t off = 8;
    while (off < len) {
        size_t sec_start = off;
        uint8_t sec_id = data[off++];
        if (sec_id > 12) return res;
        uint32_t sec_size = 0;
        int shift = 0;
        bool ok_leb = false;
        for (int b = 0; b < 5 && off < len; ++b) {
            uint8_t byte = data[off++];
            if (b == 4 && (byte & 0xF0u) != 0) return res;
            sec_size |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
            if ((byte & 0x80u) == 0) { ok_leb = true; break; }
            shift += 7;
        }
        if (!ok_leb || sec_size > len - off) return res;
        uint64_t total_sz = (off - sec_start) + static_cast<uint64_t>(sec_size);
        uint8_t kind = 4;
        if (sec_id == 10) kind = 0;       // code
        else if (sec_id == 11) kind = 2;  // data
        else if (sec_id == 0) kind = 3;   // custom/debug
        secs.push_back(SecDesc{static_cast<uint64_t>(sec_start), total_sz, kind});
        off += sec_size;
    }
    if (secs.size() < 2) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : secs) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : secs) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_class_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096 || rd_be32(data) != 0xCAFEBABEu) return res;
    uint16_t major = rd_be16(data + 6);
    if (major < 45 || major > 70) return res;
    uint16_t cp_count = rd_be16(data + 8);
    if (cp_count < 2) return res;
    size_t off = 10;
    size_t cp_start = off;
    for (uint16_t i = 1; i < cp_count; ++i) {
        if (off >= len) return res;
        uint8_t tag = data[off++];
        switch (tag) {
            case 1: {
                if (off + 2 > len) return res;
                uint16_t slen = rd_be16(data + off);
                off += 2;
                if (off + slen > len) return res;
                off += slen;
                break;
            }
            case 3: case 4: case 9: case 10: case 11: case 12: case 17: case 18:
                if (off + 4 > len) return res;
                off += 4; break;
            case 5: case 6:
                if (off + 8 > len) return res;
                off += 8; ++i; break;
            case 7: case 8: case 16: case 19: case 20:
                if (off + 2 > len) return res;
                off += 2; break;
            case 15:
                if (off + 3 > len) return res;
                off += 3; break;
            default: return res;
        }
    }
    if (off + 8 > len) return res;
    size_t cp_end = off;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    secs.push_back({static_cast<uint64_t>(cp_start), static_cast<uint64_t>(cp_end - cp_start), 2});
    secs.push_back({static_cast<uint64_t>(cp_end), static_cast<uint64_t>(len - cp_end), 4});
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : secs) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : secs) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_ar_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096 || std::memcmp(data, "!<arch>\n", 8) != 0) return res;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    size_t off = 8;
    while (off + 60 <= len) {
        const uint8_t* hdr = data + off;
        if (hdr[58] != 0x60 || hdr[59] != '\n') return res;
        uint64_t msize = 0;
        bool has_digit = false;
        for (int i = 48; i < 58; ++i) {
            uint8_t c = hdr[i];
            if (c == ' ') {
                if (has_digit) break;
                continue;
            }
            if (c < '0' || c > '9') return res;
            has_digit = true;
            if (msize > (UINT64_MAX - (c - '0')) / 10) return res;
            msize = msize * 10 + (c - '0');
        }
        if (!has_digit) return res;
        size_t payload_off = off + 60;
        if (msize > len - payload_off) return res;
        if (msize > 0) {
            uint8_t kind = 4;
            if (std::memcmp(hdr, "/               ", 16) == 0 ||
                std::memcmp(hdr, "//              ", 16) == 0 ||
                std::memcmp(hdr, "/SYM64/         ", 16) == 0 ||
                std::memcmp(hdr, "__.SYMDEF", 9) == 0) {
                kind = 2;
            } else if (std::memcmp(hdr, "debian-binary", 13) == 0 ||
                       std::memcmp(hdr, "control.tar", 11) == 0) {
                kind = 3;
            }
            secs.push_back({static_cast<uint64_t>(payload_off), msize, kind});
        }
        off = payload_off + static_cast<size_t>(msize);
        if (off & 1u) {
            if (off >= len) return res;
            ++off;
        }
    }
    if (secs.size() < 2) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : secs) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : secs) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_riff_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 32768 || std::memcmp(data, "RIFF", 4) != 0) return res;
    uint32_t riff_sz = rd_le32(data + 4);
    if (riff_sz < 4 || riff_sz > len - 8 || std::memcmp(data + 8, "WAVE", 4) == 0) return res;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    auto walk = [&](auto&& self, size_t pos, size_t end, int depth) -> bool {
        if (depth > 4) return false;
        while (pos + 8 <= end) {
            const uint8_t* fcc = data + pos;
            uint32_t csz = rd_le32(data + pos + 4);
            size_t body = pos + 8;
            if (csz > end - body) return false;
            if (std::memcmp(fcc, "LIST", 4) == 0 && csz >= 4) {
                if (!self(self, body + 4, body + csz, depth + 1)) return false;
            } else if (csz > 0) {
                uint8_t kind = 4;
                if (std::memcmp(fcc, "00dc", 4) == 0 || std::memcmp(fcc, "00db", 4) == 0 ||
                    std::memcmp(fcc, "VP8 ", 4) == 0 || std::memcmp(fcc, "VP8L", 4) == 0 ||
                    std::memcmp(fcc, "VP8X", 4) == 0 || std::memcmp(fcc, "ANMF", 4) == 0) {
                    kind = 0;
                } else if (std::memcmp(fcc, "01wb", 4) == 0 || std::memcmp(fcc, "02wb", 4) == 0 ||
                           std::memcmp(fcc, "03wb", 4) == 0) {
                    kind = 2;
                } else if (std::memcmp(fcc, "EXIF", 4) == 0 || std::memcmp(fcc, "XMP ", 4) == 0 ||
                           std::memcmp(fcc, "ICCP", 4) == 0 || std::memcmp(fcc, "INFO", 4) == 0 ||
                           std::memcmp(fcc, "ISFT", 4) == 0 || std::memcmp(fcc, "INAM", 4) == 0 ||
                           std::memcmp(fcc, "strf", 4) == 0 || std::memcmp(fcc, "strh", 4) == 0 ||
                           std::memcmp(fcc, "avih", 4) == 0 || std::memcmp(fcc, "anih", 4) == 0 ||
                           std::memcmp(fcc, "rate", 4) == 0 || std::memcmp(fcc, "seq ", 4) == 0) {
                    kind = 3;
                }
                secs.push_back({static_cast<uint64_t>(body), static_cast<uint64_t>(csz), kind});
            }
            size_t step = 8ULL + csz + (csz & 1u);
            if (step > end - pos) break;
            pos += step;
        }
        return true;
    };
    if (!walk(walk, 12, 8 + static_cast<size_t>(riff_sz), 0) || secs.size() < 2) return res;
    std::sort(secs.begin(), secs.end(), [](const SecDesc& a, const SecDesc& b) {
        return a.raw_off < b.raw_off;
    });
    std::vector<SecDesc> clean;
    clean.reserve(secs.size());
    uint64_t prev_end = 12;
    for (const auto& s : secs) {
        if (s.raw_off >= prev_end && s.raw_off + s.raw_size <= len) {
            clean.push_back(s);
            prev_end = s.raw_off + s.raw_size;
        }
    }
    if (clean.size() < 2) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : clean) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + clean.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(clean.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : clean) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_tiff_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 32768) return res;
    bool le = (data[0] == 'I' && data[1] == 'I' && data[2] == 42 && data[3] == 0);
    bool be = (data[0] == 'M' && data[1] == 'M' && data[2] == 0 && data[3] == 42);
    if (!le && !be) return res;
    auto u16 = [&](const uint8_t* p) { return le ? rd_le16(p) : rd_be16(p); };
    auto u32 = [&](const uint8_t* p) { return le ? rd_le32(p) : rd_be32(p); };
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    uint32_t ifd_off = u32(data + 4);
    for (int page = 0; page < 64 && ifd_off >= 8 && ifd_off + 2 <= len; ++page) {
        uint16_t n_ent = u16(data + ifd_off);
        size_t ent_base = static_cast<size_t>(ifd_off) + 2;
        if (static_cast<size_t>(n_ent) * 12 + 4 > len - ent_base) break;
        std::vector<uint32_t> strip_offs, strip_cnts, tile_offs, tile_cnts;
        auto read_u32_array = [&](uint16_t type, uint32_t count, uint32_t val_off, std::vector<uint32_t>& outv) {
            if (count == 0 || count > 65536) return;
            size_t esz = (type == 3) ? 2 : (type == 4) ? 4 : 0;
            if (!esz) return;
            outv.reserve(count);
            if (static_cast<uint64_t>(count) * esz <= 4) {
                const uint8_t* p = data + val_off;
                for (uint32_t i = 0; i < count; ++i)
                    outv.push_back(esz == 2 ? u16(p + i * 2) : u32(p + i * 4));
            } else {
                uint32_t off = u32(data + val_off);
                if (off > len || static_cast<uint64_t>(count) * esz > len - off) return;
                for (uint32_t i = 0; i < count; ++i)
                    outv.push_back(esz == 2 ? u16(data + off + i * 2) : u32(data + off + i * 4));
            }
        };
        for (uint16_t e = 0; e < n_ent; ++e) {
            const uint8_t* ep = data + ent_base + static_cast<size_t>(e) * 12;
            uint16_t tag = u16(ep), type = u16(ep + 2);
            uint32_t cnt = u32(ep + 4), voff = static_cast<uint32_t>(ent_base + static_cast<size_t>(e) * 12 + 8);
            if (tag == 273) read_u32_array(type, cnt, voff, strip_offs);
            else if (tag == 279) read_u32_array(type, cnt, voff, strip_cnts);
            else if (tag == 324) read_u32_array(type, cnt, voff, tile_offs);
            else if (tag == 325) read_u32_array(type, cnt, voff, tile_cnts);
            else if (tag == 700 || tag == 34675 || tag == 34665) {
                size_t esz = (type == 1 || type == 2 || type == 7) ? 1 : (type == 4 ? 4 : 0);
                if (esz && static_cast<uint64_t>(cnt) * esz > 4) {
                    uint32_t off = u32(data + voff);
                    uint64_t sz = static_cast<uint64_t>(cnt) * esz;
                    if (off < len && sz > 0 && sz <= len - off)
                        secs.push_back({off, sz, 3});
                }
            }
        }
        auto push_pairs = [&](const std::vector<uint32_t>& offs, const std::vector<uint32_t>& cnts) {
            size_t n = std::min(offs.size(), cnts.size());
            for (size_t i = 0; i < n; ++i)
                if (cnts[i] > 0 && offs[i] < len && cnts[i] <= len - offs[i])
                    secs.push_back({offs[i], cnts[i], 0});
        };
        push_pairs(strip_offs, strip_cnts);
        push_pairs(tile_offs, tile_cnts);
        ifd_off = u32(data + ent_base + static_cast<size_t>(n_ent) * 12);
    }
    if (secs.size() < 2) return res;
    std::sort(secs.begin(), secs.end(), [](const SecDesc& a, const SecDesc& b) { return a.raw_off < b.raw_off; });
    std::vector<SecDesc> clean;
    clean.reserve(secs.size());
    uint64_t prev_end = 8;
    for (const auto& s : secs) {
        if (s.raw_off >= prev_end && s.raw_off + s.raw_size <= len) {
            clean.push_back(s);
            prev_end = s.raw_off + s.raw_size;
        }
    }
    if (clean.size() < 2) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : clean) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + clean.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(clean.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : clean) { wr_le64(tr, s.raw_off); wr_le64(tr, s.raw_size); tr.push_back(s.kind); }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_coff_obj_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096) return res;
    uint16_t machine = rd_le16(data);
    if (machine != 0x8664u && machine != 0x014Cu && machine != 0xAA64u) return res;
    uint16_t nsec = rd_le16(data + 2);
    uint32_t symtab_off = rd_le32(data + 8);
    uint32_t nsyms = rd_le32(data + 12);
    uint16_t opt_hdr_sz = rd_le16(data + 16);
    if (opt_hdr_sz != 0 || nsec == 0 || nsec > 4096) return res;
    size_t sh_end = 20ULL + static_cast<size_t>(nsec) * 40ULL;
    if (sh_end > len) return res;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    secs.reserve(nsec + 2);
    for (uint16_t i = 0; i < nsec; ++i) {
        const uint8_t* sh = data + 20 + static_cast<size_t>(i) * 40ULL;
        uint32_t raw_sz = rd_le32(sh + 16);
        uint32_t raw_off = rd_le32(sh + 20);
        uint32_t ch = rd_le32(sh + 36);
        if (raw_sz == 0 || raw_off < sh_end || raw_off > len || raw_sz > len - raw_off) continue;
        uint8_t kind = 4;
        if ((ch & 0x20000000u) != 0 || (ch & 0x00000020u) != 0) kind = 0;
        else if (std::memcmp(sh, ".rdata", 6) == 0 || std::memcmp(sh, ".data", 5) == 0) kind = 2;
        else if (std::memcmp(sh, ".debug", 6) == 0 || std::memcmp(sh, ".drectve", 8) == 0) kind = 3;
        secs.push_back({raw_off, raw_sz, kind});
    }
    if (symtab_off >= sh_end && nsyms > 0) {
        uint64_t sym_sz = static_cast<uint64_t>(nsyms) * 18ULL;
        if (symtab_off <= len && sym_sz <= len - symtab_off) {
            secs.push_back({symtab_off, sym_sz, 3});
            uint64_t str_off = symtab_off + sym_sz;
            if (str_off + 4 <= len) {
                uint32_t str_sz = rd_le32(data + str_off);
                if (str_sz >= 4 && str_sz <= len - str_off) secs.push_back({str_off, str_sz, 3});
            }
        }
    }
    if (secs.size() < 2) return res;
    std::sort(secs.begin(), secs.end(), [](const SecDesc& a, const SecDesc& b) { return a.raw_off < b.raw_off; });
    std::vector<SecDesc> clean;
    clean.reserve(secs.size());
    uint64_t prev_end = sh_end;
    for (const auto& s : secs) {
        if (s.raw_off >= prev_end) {
            clean.push_back(s);
            prev_end = s.raw_off + s.raw_size;
        }
    }
    if (clean.size() < 2) return res;
    const uint8_t flags = (machine == 0x8664u || machine == 0x014Cu) ? 1u : 0u;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : clean) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        ByteVec& st = streams[s.kind];
        size_t old_sz = st.size();
        st.insert(st.end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        if (s.kind == 0 && (flags & 1u) && s.raw_size >= 16) {
            UInt32 bcj_state = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
            z7_BranchConvSt_X86_Enc(st.data() + old_sz, static_cast<SizeT>(s.raw_size), 0, &bcj_state);
        }
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + clean.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(flags);
    wr_le32(tr, static_cast<uint32_t>(clean.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : clean) {
        wr_le64(tr, s.raw_off);
        wr_le64(tr, s.raw_size);
        tr.push_back(s.kind);
    }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_dxbc_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096 || std::memcmp(data, "DXBC", 4) != 0) return res;
    uint32_t total_sz = rd_le32(data + 24);
    uint32_t n_chunks = rd_le32(data + 28);
    if (total_sz < 32 || total_sz > len || n_chunks < 2 || n_chunks > 256) return res;
    size_t hdr_end = 32ULL + static_cast<size_t>(n_chunks) * 4ULL;
    if (hdr_end > len) return res;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    secs.reserve(n_chunks);
    for (uint32_t i = 0; i < n_chunks; ++i) {
        uint32_t off = rd_le32(data + 32 + static_cast<size_t>(i) * 4ULL);
        if (off < hdr_end || static_cast<uint64_t>(off) + 8ULL > len) return res;
        const uint8_t* tag = data + off;
        uint32_t csz = rd_le32(data + off + 4);
        size_t body = static_cast<size_t>(off) + 8;
        if (csz == 0 || csz > len - body) return res;
        uint8_t kind = 4;
        if (std::memcmp(tag, "SHDR", 4) == 0 || std::memcmp(tag, "SHEX", 4) == 0 || std::memcmp(tag, "SFI0", 4) == 0) {
            kind = 0;
        } else if (std::memcmp(tag, "RDEF", 4) == 0 || std::memcmp(tag, "STAT", 4) == 0) {
            kind = 2;
        } else if (std::memcmp(tag, "ISGN", 4) == 0 || std::memcmp(tag, "OSGN", 4) == 0 ||
                   std::memcmp(tag, "PCSG", 4) == 0 || std::memcmp(tag, "ISG1", 4) == 0 ||
                   std::memcmp(tag, "OSG1", 4) == 0) {
            kind = 3;
        }
        secs.push_back({static_cast<uint64_t>(body), static_cast<uint64_t>(csz), kind});
    }
    if (secs.size() < 2) return res;
    std::sort(secs.begin(), secs.end(), [](const SecDesc& a, const SecDesc& b) { return a.raw_off < b.raw_off; });
    std::vector<SecDesc> clean;
    clean.reserve(secs.size());
    uint64_t prev_end = hdr_end;
    for (const auto& s : secs) {
        if (s.raw_off >= prev_end && s.raw_off + s.raw_size <= len) {
            clean.push_back(s);
            prev_end = s.raw_off + s.raw_size;
        }
    }
    if (clean.size() < 2) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : clean) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + clean.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(clean.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : clean) { wr_le64(tr, s.raw_off); wr_le64(tr, s.raw_size); tr.push_back(s.kind); }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_glb_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096 || rd_le32(data) != 0x46546C67u || rd_le32(data + 4) != 2u) return res;
    uint32_t total_len = rd_le32(data + 8);
    if (total_len < 20 || total_len > len) return res;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    size_t pos = 12;
    while (pos + 8 <= total_len) {
        uint32_t clen = rd_le32(data + pos);
        uint32_t ctype = rd_le32(data + pos + 4);
        size_t body = pos + 8;
        if (clen > total_len - body) return res;
        if (clen > 0) {
            uint8_t kind = 4;
            if (ctype == 0x4E4F534Au) kind = 3;      // "JSON"
            else if (ctype == 0x004E4942u) kind = 2; // "BIN\0"
            secs.push_back({static_cast<uint64_t>(body), static_cast<uint64_t>(clen), kind});
        }
        pos = body + clen;
    }
    if (secs.size() < 2) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : secs) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : secs) { wr_le64(tr, s.raw_off); wr_le64(tr, s.raw_size); tr.push_back(s.kind); }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_iff_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 32768 || std::memcmp(data, "FORM", 4) != 0) return res;
    uint32_t form_sz = rd_be32(data + 4);
    if (form_sz < 4 || form_sz > len - 8) return res;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    size_t pos = 12;
    size_t end = 8 + static_cast<size_t>(form_sz);
    while (pos + 8 <= end) {
        const uint8_t* fcc = data + pos;
        uint32_t csz = rd_be32(data + pos + 4);
        size_t body = pos + 8;
        if (csz > end - body) return res;
        if (csz > 0) {
            uint8_t kind = 4;
            if (std::memcmp(fcc, "SSND", 4) == 0 || std::memcmp(fcc, "BODY", 4) == 0 || std::memcmp(fcc, "DATA", 4) == 0) {
                kind = 2;
            } else if (std::memcmp(fcc, "COMM", 4) == 0 || std::memcmp(fcc, "NAME", 4) == 0 ||
                       std::memcmp(fcc, "AUTH", 4) == 0 || std::memcmp(fcc, "ANNO", 4) == 0 ||
                       std::memcmp(fcc, "INST", 4) == 0 || std::memcmp(fcc, "MARK", 4) == 0) {
                kind = 3;
            }
            secs.push_back({static_cast<uint64_t>(body), static_cast<uint64_t>(csz), kind});
        }
        size_t step = 8ULL + csz + (csz & 1u);
        if (step > end - pos) break;
        pos += step;
    }
    if (secs.size() < 2) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : secs) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : secs) { wr_le64(tr, s.raw_off); wr_le64(tr, s.raw_size); tr.push_back(s.kind); }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_pcap_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096) return res;
    uint32_t magic = rd_le32(data);
    bool le = (magic == 0xA1B2C3D4u || magic == 0xA1B23C4Du);
    bool be = (magic == 0xD4C3B2A1u || magic == 0x4D3CB2A1u);
    if (!le && !be) return res;
    struct SecDesc { uint64_t raw_off, raw_size; uint8_t kind; };
    std::vector<SecDesc> secs;
    uint64_t payload_sum = 0;
    size_t pos = 24;
    while (pos + 16 <= len && secs.size() <= 65536) {
        uint32_t incl_len = le ? rd_le32(data + pos + 8) : rd_be32(data + pos + 8);
        if (incl_len > 262144u || pos + 16 + static_cast<size_t>(incl_len) > len) return res;
        if (incl_len > 0) {
            secs.push_back({static_cast<uint64_t>(pos + 16), static_cast<uint64_t>(incl_len), 2});
            payload_sum += incl_len;
        }
        pos += 16 + static_cast<size_t>(incl_len);
    }
    if (secs.size() < 2 || secs.size() > 65536 || payload_sum < static_cast<uint64_t>(secs.size()) * 256ULL) return res;
    ByteVec verbatim;
    std::array<ByteVec, 5> streams;
    uint64_t cur = 0;
    for (const auto& s : secs) {
        if (s.raw_off > cur) verbatim.insert(verbatim.end(), data + cur, data + s.raw_off);
        streams[s.kind].insert(streams[s.kind].end(), data + s.raw_off, data + s.raw_off + s.raw_size);
        cur = s.raw_off + s.raw_size;
    }
    if (cur < len) verbatim.insert(verbatim.end(), data + cur, data + len);
    ByteVec tr;
    tr.reserve(2 + 4 + 8 + 40 + secs.size() * 17 + len);
    tr.push_back(1);
    tr.push_back(0); // flags=0: NO x86 BCJ
    wr_le32(tr, static_cast<uint32_t>(secs.size()));
    wr_le64(tr, static_cast<uint64_t>(verbatim.size()));
    for (int k = 0; k < 5; ++k) wr_le64(tr, static_cast<uint64_t>(streams[k].size()));
    for (const auto& s : secs) { wr_le64(tr, s.raw_off); wr_le64(tr, s.raw_size); tr.push_back(s.kind); }
    tr.insert(tr.end(), verbatim.begin(), verbatim.end());
    for (int k = 0; k < 5; ++k) tr.insert(tr.end(), streams[k].begin(), streams[k].end());
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_PE_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_ppm_ycocg(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096 || data[0] != 'P' || data[1] != '6') return res;
    size_t pos = 2;
    auto is_ws = [](uint8_t c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    auto read_uint = [&](uint32_t& out) -> bool {
        while (pos < len) {
            if (is_ws(data[pos])) { ++pos; continue; }
            if (data[pos] == '#') { while (pos < len && data[pos] != '\n') ++pos; continue; }
            break;
        }
        if (pos >= len || data[pos] < '0' || data[pos] > '9') return false;
        uint64_t v = 0;
        while (pos < len && data[pos] >= '0' && data[pos] <= '9') {
            v = v * 10 + (data[pos++] - '0');
            if (v > 0xFFFFFFFFULL) return false;
        }
        out = static_cast<uint32_t>(v);
        return true;
    };
    uint32_t w = 0, h = 0, maxval = 0;
    if (!read_uint(w) || !read_uint(h) || !read_uint(maxval)) return res;
    if (maxval != 255 || w < 8 || h < 8 || pos >= len || !is_ws(data[pos])) return res;
    size_t pix_off = pos + 1;
    uint64_t n_pix = static_cast<uint64_t>(w) * h;
    uint64_t row_stride = static_cast<uint64_t>(w) * 3ULL;
    uint64_t pix_bytes = n_pix * 3ULL;
    if (pix_off > len || pix_bytes > len - pix_off || row_stride > 0xFFFFFFFFULL) return res;
    // Reuse FMT_BMP_YCOCG (decode_bmp_ycocg outputs BGR, so swap R/B here to restore RGB bit-exact!)
    ByteVec tr;
    tr.resize(17 + len);
    tr[0] = 3;
    uint32_t po32 = static_cast<uint32_t>(pix_off);
    uint32_t rs32 = static_cast<uint32_t>(row_stride);
    std::memcpy(tr.data() + 1, &po32, 4);
    std::memcpy(tr.data() + 5, &w, 4);
    std::memcpy(tr.data() + 9, &h, 4);
    std::memcpy(tr.data() + 13, &rs32, 4);
    std::memcpy(tr.data() + 17, data, pix_off);
    const uint8_t* px = data + pix_off;
    uint8_t* pG = tr.data() + 17 + pix_off;
    uint8_t* pRG = pG + n_pix;
    uint8_t* pBG = pRG + n_pix;
    for (uint64_t i = 0; i < n_pix; ++i) {
        uint8_t r = px[i * 3 + 0];
        uint8_t g = px[i * 3 + 1];
        uint8_t b = px[i * 3 + 2];
        pG[i] = g;
        pBG[i] = static_cast<uint8_t>(r - g);
        pRG[i] = static_cast<uint8_t>(b - g);
    }
    uint64_t tail_off = pix_off + pix_bytes;
    if (tail_off < len) std::memcpy(pG + pix_bytes, data + tail_off, static_cast<size_t>(len - tail_off));
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_BMP_YCOCG;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_bmp_ycocg(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 16384 || data[0] != 'B' || data[1] != 'M') return res;
    uint32_t bf_size = rd_le32(data + 2);
    uint32_t pix_off = rd_le32(data + 10);
    uint32_t dib_sz = rd_le32(data + 14);
    if (dib_sz < 40 || pix_off < 54 || pix_off >= len || bf_size > len) return res;
    int32_t w = static_cast<int32_t>(rd_le32(data + 18));
    int32_t h_raw = static_cast<int32_t>(rd_le32(data + 22));
    uint16_t bpp = rd_le16(data + 28);
    uint32_t comp = rd_le32(data + 30);
    if (comp != 0 || (bpp != 24 && bpp != 32) || w <= 0 || h_raw == 0) return res;
    uint64_t h = static_cast<uint64_t>(h_raw < 0 ? -static_cast<int64_t>(h_raw) : h_raw);
    uint64_t bpp_bytes = bpp / 8;
    uint64_t row_bytes = static_cast<uint64_t>(w) * bpp_bytes;
    uint64_t row_stride = (row_bytes + 3ULL) & ~3ULL;
    uint64_t pix_bytes = row_stride * h;
    if (pix_bytes < 4096 || pix_bytes > len - pix_off) return res;
    uint64_t n_pix = static_cast<uint64_t>(w) * h;

    ByteVec tr;
    tr.reserve(17 + len);
    tr.push_back(static_cast<uint8_t>(bpp_bytes));
    wr_le32(tr, pix_off);
    wr_le32(tr, static_cast<uint32_t>(w));
    wr_le32(tr, static_cast<uint32_t>(h));
    wr_le32(tr, static_cast<uint32_t>(row_stride));
    tr.insert(tr.end(), data, data + pix_off);
    size_t pbase = tr.size();
    tr.resize(pbase + static_cast<size_t>(n_pix * bpp_bytes) + (len - pix_off - static_cast<size_t>(pix_bytes)) + static_cast<size_t>((row_stride - row_bytes) * h));
    uint8_t* pG = tr.data() + pbase;
    uint8_t* pRG = pG + n_pix;
    uint8_t* pBG = pRG + n_pix;
    uint8_t* pA = (bpp_bytes == 4) ? (pBG + n_pix) : nullptr;
    uint8_t* pad_dst = tr.data() + pbase + static_cast<size_t>(n_pix * bpp_bytes);
    size_t row_pad = static_cast<size_t>(row_stride - row_bytes);
    uint64_t idx = 0;
    for (uint64_t y = 0; y < h; ++y) {
        const uint8_t* rp = data + pix_off + static_cast<size_t>(y * row_stride);
        for (int32_t x = 0; x < w; ++x, ++idx) {
            uint8_t b = rp[x * bpp_bytes];
            uint8_t g = rp[x * bpp_bytes + 1];
            uint8_t r = rp[x * bpp_bytes + 2];
            pG[idx] = g;
            pRG[idx] = static_cast<uint8_t>(r - g);
            pBG[idx] = static_cast<uint8_t>(b - g);
            if (pA) pA[idx] = rp[x * 4 + 3];
        }
        if (row_pad > 0) {
            std::memcpy(pad_dst, rp + row_bytes, row_pad);
            pad_dst += row_pad;
        }
    }
    size_t tail_off = pix_off + static_cast<size_t>(pix_bytes);
    if (tail_off < len) {
        std::memcpy(pad_dst, data + tail_off, len - tail_off);
    }
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_BMP_YCOCG;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline bool decode_bmp_ycocg(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (!src || len < 17) return false;
    uint8_t bpp_bytes = src[0];
    if (bpp_bytes != 3 && bpp_bytes != 4) return false;
    uint32_t pix_off = rd_le32(src + 1);
    uint32_t w = rd_le32(src + 5);
    uint32_t h = rd_le32(src + 9);
    uint32_t row_stride = rd_le32(src + 13);
    if (len - 17 != expected_orig || w == 0 || h == 0) return false;
    uint64_t row_bytes = static_cast<uint64_t>(w) * bpp_bytes;
    uint64_t pix_bytes = static_cast<uint64_t>(row_stride) * h;
    uint64_t n_pix = static_cast<uint64_t>(w) * h;
    if (row_stride < row_bytes || pix_off > expected_orig || pix_bytes > expected_orig - pix_off) return false;
    out.resize(static_cast<size_t>(expected_orig));
    std::memcpy(out.data(), src + 17, pix_off);
    const uint8_t* pG = src + 17 + pix_off;
    const uint8_t* pRG = pG + n_pix;
    const uint8_t* pBG = pRG + n_pix;
    const uint8_t* pA = (bpp_bytes == 4) ? (pBG + n_pix) : nullptr;
    const uint8_t* pad_src = pG + n_pix * bpp_bytes;
    size_t row_pad = static_cast<size_t>(row_stride - row_bytes);
    uint64_t idx = 0;
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* rp = out.data() + pix_off + static_cast<size_t>(static_cast<uint64_t>(y) * row_stride);
        uint32_t x = 0;
        if (bpp_bytes == 4) {
#ifdef __SSE2__
            for (; x + 16 <= w; x += 16, idx += 16) {
                __m128i g  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pG + idx));
                __m128i rg = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pRG + idx));
                __m128i bg = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pBG + idx));
                __m128i a  = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pA + idx));
                __m128i b  = _mm_add_epi8(bg, g);
                __m128i r  = _mm_add_epi8(rg, g);
                __m128i bg_lo = _mm_unpacklo_epi8(b, g);
                __m128i bg_hi = _mm_unpackhi_epi8(b, g);
                __m128i ra_lo = _mm_unpacklo_epi8(r, a);
                __m128i ra_hi = _mm_unpackhi_epi8(r, a);
                uint8_t* dst = rp + static_cast<size_t>(x) * 4;
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst +  0), _mm_unpacklo_epi16(bg_lo, ra_lo));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 16), _mm_unpackhi_epi16(bg_lo, ra_lo));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 32), _mm_unpacklo_epi16(bg_hi, ra_hi));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 48), _mm_unpackhi_epi16(bg_hi, ra_hi));
            }
#endif
            for (; x < w; ++x, ++idx) {
                uint8_t g = pG[idx];
                rp[x * 4]     = static_cast<uint8_t>(pBG[idx] + g);
                rp[x * 4 + 1] = g;
                rp[x * 4 + 2] = static_cast<uint8_t>(pRG[idx] + g);
                rp[x * 4 + 3] = pA[idx];
            }
        } else {
            for (; x < w; ++x, ++idx) {
                uint8_t g = pG[idx];
                rp[x * 3]     = static_cast<uint8_t>(pBG[idx] + g);
                rp[x * 3 + 1] = g;
                rp[x * 3 + 2] = static_cast<uint8_t>(pRG[idx] + g);
            }
        }
        if (row_pad > 0) {
            std::memcpy(rp + row_bytes, pad_src, row_pad);
            pad_src += row_pad;
        }
    }
    size_t tail_off = pix_off + static_cast<size_t>(pix_bytes);
    if (tail_off < expected_orig) {
        std::memcpy(out.data() + tail_off, pad_src, static_cast<size_t>(expected_orig) - tail_off);
    }
    return true;
}

inline SfpResult encode_tga_ycocg(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 18 + 64 || data[1] != 0 || data[2] != 2) return res;
    uint8_t bpp = data[16];
    if (bpp != 24 && bpp != 32) return res;
    uint32_t w = rd_le16(data + 12);
    uint32_t h = rd_le16(data + 14);
    if (w < 8 || h < 8) return res;
    uint8_t bpp_bytes = bpp / 8;
    uint64_t pix_off = 18ULL + data[0];
    uint64_t n_pix = static_cast<uint64_t>(w) * h;
    uint64_t row_stride = static_cast<uint64_t>(w) * bpp_bytes;
    uint64_t pix_bytes = n_pix * bpp_bytes;
    if (pix_off > len || pix_bytes > len - pix_off || row_stride > 0xFFFFFFFFULL) return res;
    // Reuse exact FMT_BMP_YCOCG 17-byte header & decode_bmp_ycocg verbatim (0 new decoder code!)
    ByteVec tr;
    tr.resize(17 + len);
    tr[0] = bpp_bytes;
    uint32_t po32 = static_cast<uint32_t>(pix_off);
    uint32_t rs32 = static_cast<uint32_t>(row_stride);
    std::memcpy(tr.data() + 1, &po32, 4);
    std::memcpy(tr.data() + 5, &w, 4);
    std::memcpy(tr.data() + 9, &h, 4);
    std::memcpy(tr.data() + 13, &rs32, 4);
    std::memcpy(tr.data() + 17, data, static_cast<size_t>(pix_off));
    const uint8_t* px = data + pix_off;
    uint8_t* pG = tr.data() + 17 + pix_off;
    uint8_t* pRG = pG + n_pix;
    uint8_t* pBG = pRG + n_pix;
    uint8_t* pA = (bpp_bytes == 4) ? (pBG + n_pix) : nullptr;
    for (uint64_t i = 0; i < n_pix; ++i) {
        uint8_t b = px[i * bpp_bytes + 0];
        uint8_t g = px[i * bpp_bytes + 1];
        uint8_t r = px[i * bpp_bytes + 2];
        pG[i] = g;
        pRG[i] = static_cast<uint8_t>(r - g);
        pBG[i] = static_cast<uint8_t>(b - g);
        if (pA) pA[i] = px[i * 4 + 3];
    }
    uint64_t tail_off = pix_off + pix_bytes;
    if (tail_off < len) {
        std::memcpy(pG + pix_bytes, data + tail_off, static_cast<size_t>(len - tail_off));
    }
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_BMP_YCOCG;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline SfpResult encode_utf16_split(const uint8_t* data, size_t len) {
    SfpResult res;
    if (!data || len < 4096) return res;
    const size_t sample_pairs = std::min<size_t>(len / 2, 8192);
    if (sample_pairs < 1024) return res;
    const bool has_bom = (data[0] == 0xFF && data[1] == 0xFE) || (data[0] == 0xFE && data[1] == 0xFF);
    if (!has_bom) {
        size_t zero_odd = 0, zero_even = 0;
        for (size_t i = 0; i < sample_pairs; ++i) {
            zero_odd += (data[i * 2 + 1] == 0);
            zero_even += (data[i * 2] == 0);
        }
        const size_t thresh = (sample_pairs * 80) / 100;
        if (zero_odd < thresh && zero_even < thresh) return res;
        const size_t max_other = (sample_pairs * 30) / 100;
        if (zero_odd >= thresh && zero_even > max_other) return res;
        if (zero_even >= thresh && zero_odd > max_other) return res;
    }
    const size_t n_pairs = len / 2;
    const uint8_t has_odd = static_cast<uint8_t>(len & 1u);
    ByteVec tr(1 + len);
    tr[0] = has_odd;
    uint8_t* lo = tr.data() + 1;
    uint8_t* hi = lo + n_pairs;
    for (size_t i = 0; i < n_pairs; ++i) {
        lo[i] = data[i * 2];
        hi[i] = data[i * 2 + 1];
    }
    if (has_odd) tr[1 + n_pairs * 2] = data[len - 1];
    if (!probe_prefers_transform(data, len, tr.data(), tr.size(), false)) return res;
    res.applied = true;
    res.fmt_id = FMT_UTF16_SPLIT;
    res.inner_codec = 5;
    res.data = std::move(tr);
    return res;
}

inline bool decode_utf16_split(const uint8_t* src, size_t len, uint64_t expected_orig, ByteVec& out) {
    if (!src || len < 1 || len - 1 != expected_orig) return false;
    const uint8_t has_odd = src[0];
    if (has_odd != static_cast<uint8_t>(expected_orig & 1u)) return false;
    const size_t n_pairs = static_cast<size_t>(expected_orig / 2);
    const uint8_t* lo = src + 1;
    const uint8_t* hi = lo + n_pairs;
    out.resize(static_cast<size_t>(expected_orig));
    size_t i = 0;
#ifdef __SSE2__
    uint8_t* dst = out.data();
    for (; i + 16 <= n_pairs; i += 16) {
        __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(lo + i));
        __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(hi + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2), _mm_unpacklo_epi8(a, b));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2 + 16), _mm_unpackhi_epi8(a, b));
    }
#endif
    for (; i < n_pairs; ++i) {
        out[i * 2] = lo[i];
        out[i * 2 + 1] = hi[i];
    }
    if (has_odd) out[expected_orig - 1] = src[1 + n_pairs * 2];
    return true;
}

inline bool sfp_decode(uint8_t fmt_id, const uint8_t* data, size_t len, uint64_t expected_orig, ByteVec& out) {
    switch (fmt_id) {
        case FMT_WAV_LPC:    return decode_wav_lpc(data, len, out);
        case FMT_CSV_COL:    return decode_csv_col(data, len, expected_orig, out);
        case FMT_FASTQ:      return decode_fastq(data, len, expected_orig, out);
        case FMT_FLOAT_BP:   return decode_float_bp(data, len, expected_orig, out);
        case FMT_SQLITE:     return decode_sqlite(data, len, expected_orig, out);
        case FMT_PDF_STREAM: return decode_pdf_stream(data, len, expected_orig, out);
        case FMT_PARQUET:    return decode_parquet(data, len, expected_orig, out);
        case FMT_GIT_OBJ:       return decode_git_obj(data, len, expected_orig, out);
        case FMT_DDS_BCN: return decode_dds_bcn(data, len, expected_orig, out);
        case FMT_DEX: return decode_dex(data, len, expected_orig, out);
        case FMT_TTF_FONT: return decode_ttf_font(data, len, expected_orig, out);
        case FMT_MESH_3D: return decode_mesh_3d(data, len, expected_orig, out);
        case FMT_SOURCEMAP: return decode_sourcemap(data, len, expected_orig, out);
        case FMT_PE_SPLIT: return decode_pe_split(data, len, expected_orig, out);
        case FMT_GZIP_PREFLATE: return decode_gzip_preflate(data, len, expected_orig, out);
        case FMT_PNG_PREFLATE:  return decode_png_preflate(data, len, expected_orig, out);
        case FMT_UTF16_SPLIT:   return decode_utf16_split(data, len, expected_orig, out);
        case FMT_BMP_YCOCG:     return decode_bmp_ycocg(data, len, expected_orig, out);
        default: return false;
    }
}

} // namespace precond_fmt
} // namespace prism

#endif // PRISM_PRECOND_FORMATS_HPP
