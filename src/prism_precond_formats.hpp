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
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + 2);
}
inline void wr_le32(ByteVec& out, uint32_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + 4);
}
inline void wr_le64(ByteVec& out, uint64_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + 8);
}

inline size_t fast_probe_comp_size(const uint8_t* data, size_t len, bool use_bsc, int lc = 3, int lp = 0) {
    if (!data || len == 0) return 0;
    constexpr size_t SL = 65536;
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
            for (size_t i = st; i < en; ++i) {
                int32_t s1 = (i >= 1) ? s[i - 1] : 0;
                int32_t s2 = (i >= 2) ? s[i - 2] : s1;
                int32_t s3 = (i >= 3) ? s[i - 3] : s2;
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
            for (size_t i = st; i < en; ++i) {
                int32_t s1 = (i >= 1) ? s[i - 1] : 0;
                int32_t s2 = (i >= 2) ? s[i - 2] : s1;
                int32_t s3 = (i >= 3) ? s[i - 3] : s2;
                int32_t pred = (best_ord == 1) ? s1 : ((best_ord == 2) ? (2 * s1 - s2) : (3 * s1 - 3 * s2 + s3));
                int32_t r = s[i] - pred;
                uint32_t zz = (static_cast<uint32_t>(r) << 1) ^ static_cast<uint32_t>(r >> 31);
                uint16_t u16 = static_cast<uint16_t>(zz);
                lo_plane[plane_off + i] = static_cast<uint8_t>(u16 & 0xFF);
                hi_plane[plane_off + i] = static_cast<uint8_t>((u16 >> 8) & 0xFF);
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
            for (size_t i = st; i < en; ++i) {
                uint16_t u16 = static_cast<uint16_t>(lo_plane[plane_off + i]) |
                               (static_cast<uint16_t>(hi_plane[plane_off + i]) << 8);
                int16_t r16 = static_cast<int16_t>((u16 >> 1) ^ (~(u16 & 1u) + 1u));
                int32_t s1 = (i >= 1) ? s[i - 1] : 0;
                int32_t s2 = (i >= 2) ? s[i - 2] : s1;
                int32_t s3 = (i >= 3) ? s[i - 3] : s2;
                int32_t pred = (ord == 1) ? s1 : ((ord == 2) ? (2 * s1 - s2) : (3 * s1 - 3 * s2 + s3));
                s[i] = pred + static_cast<int32_t>(r16);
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

    out.clear();
    out.reserve(static_cast<size_t>(expected_orig));
    uint32_t reg_i = 0, fb_i = 0;
    for (uint32_t ri = 0; ri < n_rows; ++ri) {
        uint8_t ef = row_eols[ri];
        uint8_t eol = ef & 0x7Fu;
        if (ef & 0x80u) {
            if (fb_i >= n_fb) return false;
            out.insert(out.end(), src + fb_spans[fb_i].first, src + fb_spans[fb_i].first + fb_spans[fb_i].second);
            ++fb_i;
        } else {
            if (reg_i >= n_reg) return false;
            for (uint32_t ci = 0; ci < n_cols; ++ci) {
                if (ci > 0) out.push_back(static_cast<uint8_t>(delim));
                const auto& sp = cols[ci][reg_i];
                out.insert(out.end(), src + sp.first, src + sp.first + sp.second);
            }
            ++reg_i;
        }
        if (eol == 2) { out.push_back('\r'); out.push_back('\n'); }
        else if (eol == 1) { out.push_back('\n'); }
    }
    return out.size() == expected_orig;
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

    out.clear();
    out.reserve(static_cast<size_t>(expected_orig));
    size_t ho = 0, po = 0, qo = 0;
    uint64_t base_idx = 0;
    std::vector<uint8_t> prev_hdr;
    auto push_eol = [&](uint8_t eol) {
        if (eol == 2) { out.push_back('\r'); out.push_back('\n'); }
        else if (eol == 1) { out.push_back('\n'); }
    };
    auto copy_next = [&](const uint8_t* base, size_t tot, size_t& off, uint8_t eol) -> bool {
        const uint8_t* nl = static_cast<const uint8_t*>(std::memchr(base + off, '\n', tot - off));
        if (!nl) return false;
        size_t l = static_cast<size_t>(nl - (base + off));
        out.insert(out.end(), base + off, base + off + l);
        off += l + 1;
        push_eol(eol);
        return true;
    };
    static const char kBases[4] = {'A', 'C', 'G', 'T'};
    for (uint32_t i = 0; i < n_rec; ++i) {
        uint8_t e = eols[i];
        if (ho + 4 > hs) return false;
        uint16_t common = rd_le16(hp + ho);
        uint16_t suf = rd_le16(hp + ho + 2);
        ho += 4;
        if (common > prev_hdr.size() || ho + suf > hs) return false;
        std::vector<uint8_t> cur_hdr;
        cur_hdr.reserve(common + suf);
        cur_hdr.insert(cur_hdr.end(), prev_hdr.begin(), prev_hdr.begin() + common);
        cur_hdr.insert(cur_hdr.end(), hp + ho, hp + ho + suf);
        ho += suf;
        out.insert(out.end(), cur_hdr.begin(), cur_hdr.end());
        push_eol(e & 3u);
        prev_hdr = std::move(cur_hdr);

        uint32_t slen = rd_le32(sl_ptr + i * 4ULL);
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
            out.push_back(ch);
            ++base_idx;
        }
        push_eol((e >> 2) & 3u);

        if (!copy_next(pp, ps, po, (e >> 4) & 3u)) return false;
        if (!copy_next(qp, qs, qo, (e >> 6) & 3u)) return false;
    }
    return out.size() == expected_orig;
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
    if (xor_mode == 0) {
        for (size_t i = 0; i < n_elems; ++i) {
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
    std::vector<unsigned char> comp_in(data + pos, data + pos + deflate_len);
    std::vector<unsigned char> unpacked, recon_meta, re_comp;
    if (!preflate_decode(unpacked, recon_meta, comp_in)) return res;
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
    std::vector<unsigned char> recon_meta(src + pos, src + pos + recon_len); pos += recon_len;
    std::vector<unsigned char> unpacked(src + pos, src + len);
    std::vector<unsigned char> re_comp;
    if (!preflate_reencode(re_comp, recon_meta, unpacked)) return false;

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
// Forward declarations for formats defined below sfp_encode
// ============================================================================
inline bool encode_dds_bcn(const uint8_t* data, size_t len, SfpResult& res);
inline SfpResult encode_dex(const uint8_t* data, size_t len);
inline SfpResult encode_ttf_font(const uint8_t* data, size_t len);
inline bool encode_mesh_3d(const uint8_t* data, size_t len, SfpResult& res);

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
    if (len >= 16384) {
        if (auto r = encode_float_bp(data, len); r.applied) return r;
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
    for (size_t t = 0; t < tc; ++t) {
        const uint8_t* tri = tris + t * 50;
        for (size_t p = 0; p < 48; ++p) planes[p * tc + t] = tri[p];
        attr_dst[t * 2]     = tri[48];
        attr_dst[t * 2 + 1] = tri[49];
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
    for (size_t t = 0; t < tc; ++t) {
        uint8_t* tri = tris + t * 50;
        for (size_t p = 0; p < 48; ++p) tri[p] = planes[p * tc + t];
        tri[48] = attr_src[t * 2];
        tri[49] = attr_src[t * 2 + 1];
    }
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
        case FMT_GZIP_PREFLATE: return decode_gzip_preflate(data, len, expected_orig, out);
        default: return false;
    }
}

} // namespace precond_fmt
} // namespace prism

#endif // PRISM_PRECOND_FORMATS_HPP
