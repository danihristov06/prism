#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>
#include <omp.h>
#include "prism_buf.hpp"

namespace prism::cm {

// ---------------------------------------------------------------------------
// 12-bit probability <-> 12-bit logit (stretch / squash) lookup tables
// ---------------------------------------------------------------------------
struct Tables {
    int16_t stretch[4096];
    uint16_t squash[4096]; // indexed by logit + 2048 in [0..4095]

    Tables() {
        for (int i = 0; i < 4096; ++i) {
            double p = (i + 0.5) / 4096.0;
            double x = std::log(p / (1.0 - p)) * 256.0;
            int xi = static_cast<int>(std::llround(x));
            if (xi < -2047) xi = -2047;
            if (xi > 2047) xi = 2047;
            stretch[i] = static_cast<int16_t>(xi);
        }
        for (int i = 0; i < 4096; ++i) {
            double x = (i - 2048) / 256.0;
            double p = 1.0 / (1.0 + std::exp(-x));
            int pi = static_cast<int>(std::llround(p * 4096.0));
            if (pi < 1) pi = 1;
            if (pi > 4095) pi = 4095;
            squash[i] = static_cast<uint16_t>(pi);
        }
    }
};

inline const Tables& tables() {
    static const Tables t;
    return t;
}

inline int16_t stretch_p(int p) {
    if (p < 1) p = 1;
    if (p > 4095) p = 4095;
    return tables().stretch[p];
}

inline int squash_x(int x) {
    if (x < -2047) x = -2047;
    if (x > 2047) x = 2047;
    return tables().squash[x + 2048];
}

// ---------------------------------------------------------------------------
// 32-bit Binary Arithmetic Coder (12-bit probability p in [1..4095])
// ---------------------------------------------------------------------------
struct RangeEnc {
    uint32_t low = 0;
    uint32_t high = 0xFFFFFFFFu;
    ByteVec out;

    void encode(int p12, int bit) {
        uint32_t mid = low + ((static_cast<uint64_t>(high - low) * static_cast<uint32_t>(p12)) >> 12);
        if (bit) {
            high = mid;
        } else {
            low = mid + 1;
        }
        while (((low ^ high) & 0xFF000000u) == 0) {
            out.push_back(static_cast<uint8_t>(high >> 24));
            low <<= 8;
            high = (high << 8) | 0xFFu;
        }
    }

    void flush() {
        for (int i = 0; i < 4; ++i) {
            out.push_back(static_cast<uint8_t>(high >> 24));
            high <<= 8;
        }
    }
};

struct RangeDec {
    const uint8_t* ptr = nullptr;
    size_t pos = 0;
    size_t len = 0;
    uint32_t low = 0;
    uint32_t high = 0xFFFFFFFFu;
    uint32_t code = 0;

    void init(const uint8_t* p, size_t l) {
        ptr = p;
        pos = 0;
        len = l;
        low = 0;
        high = 0xFFFFFFFFu;
        code = 0;
        for (int i = 0; i < 4; ++i) {
            code = (code << 8) | (pos < len ? ptr[pos++] : 0);
        }
    }

    int decode(int p12) {
        uint32_t mid = low + ((static_cast<uint64_t>(high - low) * static_cast<uint32_t>(p12)) >> 12);
        int bit = (code <= mid) ? 1 : 0;
        if (bit) {
            high = mid;
        } else {
            low = mid + 1;
        }
        while (((low ^ high) & 0xFF000000u) == 0) {
            low <<= 8;
            high = (high << 8) | 0xFFu;
            code = (code << 8) | (pos < len ? ptr[pos++] : 0);
        }
        return bit;
    }
};

// ---------------------------------------------------------------------------
// Fast 64-bit mixer hash
// ---------------------------------------------------------------------------
inline uint32_t mix_hash(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return static_cast<uint32_t>(x);
}

// ---------------------------------------------------------------------------
// Adaptive 16-bit stationary probability counter (Q4: 2048 << 4 = 32768)
// ---------------------------------------------------------------------------
inline int update_prob(uint16_t& cell, int bit, int rate_shift) {
    int p16 = cell;
    int target = bit ? 65535 : 0;
    cell = static_cast<uint16_t>(p16 + ((target - p16) >> rate_shift));
    int p12 = p16 >> 4;
    if (p12 < 1) p12 = 1;
    if (p12 > 4095) p12 = 4095;
    return p12;
}

inline int peek_prob(uint16_t cell) {
    int p12 = cell >> 4;
    if (p12 < 1) p12 = 1;
    if (p12 > 4095) p12 = 4095;
    return p12;
}

// ---------------------------------------------------------------------------
// Context Mixer Engine (9 models + 128-context logistic mixer + 2-stage SSE)
// ---------------------------------------------------------------------------
class CmEngine {
public:
    static constexpr int N_MODELS = 9;
    static constexpr size_t SZ_O0 = 256;
    static constexpr size_t SZ_O1 = 65536;
    static constexpr size_t SZ_O2 = 1u << 21; // 2M
    static constexpr size_t SZ_O3 = 1u << 22; // 4M
    static constexpr size_t SZ_O4 = 1u << 22; // 4M
    static constexpr size_t SZ_O6 = 1u << 22; // 4M
    static constexpr size_t SZ_SP = 1u << 20; // 1M
    static constexpr size_t SZ_WD = 1u << 21; // 2M
    static constexpr size_t SZ_MM = 1u << 20; // 1M match-model index

    std::vector<uint16_t> t_o0;
    std::vector<uint16_t> t_o1;
    std::vector<uint16_t> t_o2;
    std::vector<uint16_t> t_o3;
    std::vector<uint16_t> t_o4;
    std::vector<uint16_t> t_o6;
    std::vector<uint16_t> t_sp;
    std::vector<uint16_t> t_wd;
    std::vector<uint32_t> match_pos;

    // 128 mixer contexts: (c1 >> 4) * 8 + bit_pos
    std::array<std::array<int32_t, N_MODELS>, 128> weights{};

    // SSE: 65536 * 17 quantized logit points
    std::vector<uint16_t> sse;

    // Rolling byte history
    uint8_t c1 = 0, c2 = 0, c3 = 0, c4 = 0, c5 = 0, c6 = 0;
    uint32_t word_h = 0;
    uint32_t match_idx = 0;
    int match_len = 0;
    const uint8_t* buf_ptr = nullptr;
    size_t byte_pos = 0;

    CmEngine() {
        t_o0.assign(SZ_O0, 32768);
        t_o1.assign(SZ_O1, 32768);
        t_o2.assign(SZ_O2, 32768);
        t_o3.assign(SZ_O3, 32768);
        t_o4.assign(SZ_O4, 32768);
        t_o6.assign(SZ_O6, 32768);
        t_sp.assign(SZ_SP, 32768);
        t_wd.assign(SZ_WD, 32768);
        match_pos.assign(SZ_MM, 0xFFFFFFFFu);

        for (auto& wv : weights) {
            wv.fill(1024); // equal initial weights
        }

        sse.resize(65536 * 17);
        for (size_t ctx = 0; ctx < 65536; ++ctx) {
            for (int q = 0; q < 17; ++q) {
                int x = (q - 8) * 256;
                int p = squash_x(x);
                sse[ctx * 17 + q] = static_cast<uint16_t>(p << 4);
            }
        }
    }

    inline void begin_byte(const uint8_t* data, size_t pos) {
        buf_ptr = data;
        byte_pos = pos;
        if (pos >= 4) {
            uint32_t key4;
            std::memcpy(&key4, data + pos - 4, 4);
            uint32_t h = mix_hash(key4) & (SZ_MM - 1);
            uint32_t prev = match_pos[h];
            match_pos[h] = static_cast<uint32_t>(pos);
            if (prev != 0xFFFFFFFFu && prev < pos) {
                size_t m = 0;
                while (m < 64 && prev >= m + 1 && pos >= m + 1 &&
                       data[prev - 1 - m] == data[pos - 1 - m]) {
                    ++m;
                }
                if (m >= 4) {
                    match_idx = prev;
                    match_len = static_cast<int>(m);
                } else {
                    match_len = 0;
                }
            } else {
                match_len = 0;
            }
        } else {
            match_len = 0;
        }
    }

    inline void end_byte(uint8_t b) {
        c6 = c5; c5 = c4; c4 = c3; c3 = c2; c2 = c1; c1 = b;
        if ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') ||
            (b >= '0' && b <= '9') || b == '_' || b == '$') {
            word_h = word_h * 131u + b;
        } else {
            word_h = (word_h ^ (static_cast<uint32_t>(b) << 16)) * 31u;
        }
    }

    // Predict next bit, return final 12-bit probability, and store state for update()
    struct BitState {
        int bit_pos;
        uint8_t ctx_bits;
        int32_t x[N_MODELS];
        int mix_ctx;
        int mixed_p;
        size_t sse_idx0;
        size_t sse_idx1;
        int sse_frac;
        size_t i2, i3, i4, i6, isp, iwd;
        size_t io1;
    };

    inline int predict(int bit_pos, uint8_t ctx_bits, BitState& st) {
        st.bit_pos = bit_pos;
        st.ctx_bits = ctx_bits;

        st.io1 = (static_cast<size_t>(c1) << 8) | ctx_bits;
        uint64_t h12 = (static_cast<uint64_t>(c2) << 16) | (static_cast<uint64_t>(c1) << 8) | ctx_bits;
        st.i2 = mix_hash(h12) & (SZ_O2 - 1);
        uint64_t h13 = (static_cast<uint64_t>(c3) << 24) | h12;
        st.i3 = mix_hash(h13) & (SZ_O3 - 1);
        uint64_t h14 = (static_cast<uint64_t>(c4) << 32) ^ h13;
        st.i4 = mix_hash(h14) & (SZ_O4 - 1);
        uint64_t h16 = (static_cast<uint64_t>(c6) << 40) ^ (static_cast<uint64_t>(c5) << 32) ^ h14;
        st.i6 = mix_hash(h16) & (SZ_O6 - 1);
        uint64_t hsp = (static_cast<uint64_t>(c3) << 16) | (static_cast<uint64_t>(c1) << 8) | ctx_bits;
        st.isp = mix_hash(hsp) & (SZ_SP - 1);
        uint64_t hwd = (static_cast<uint64_t>(word_h) << 8) | ctx_bits;
        st.iwd = mix_hash(hwd) & (SZ_WD - 1);

        st.x[0] = stretch_p(peek_prob(t_o0[ctx_bits]));
        st.x[1] = stretch_p(peek_prob(t_o1[st.io1]));
        st.x[2] = stretch_p(peek_prob(t_o2[st.i2]));
        st.x[3] = stretch_p(peek_prob(t_o3[st.i3]));
        st.x[4] = stretch_p(peek_prob(t_o4[st.i4]));
        st.x[5] = stretch_p(peek_prob(t_o6[st.i6]));
        st.x[6] = stretch_p(peek_prob(t_sp[st.isp]));
        st.x[7] = stretch_p(peek_prob(t_wd[st.iwd]));

        int mm_logit = 0;
        if (match_len >= 4 && buf_ptr) {
            int mbit = (buf_ptr[match_idx] >> (7 - bit_pos)) & 1;
            int conf = std::min(1900, 500 + match_len * 45);
            mm_logit = mbit ? conf : -conf;
        }
        st.x[8] = mm_logit;

        st.mix_ctx = ((c1 >> 4) << 3) | bit_pos;
        const auto& w = weights[st.mix_ctx];
        int64_t sum = 0;
        for (int k = 0; k < N_MODELS; ++k) {
            sum += static_cast<int64_t>(w[k]) * st.x[k];
        }
        int mixed_logit = static_cast<int>(sum >> 12);
        st.mixed_p = squash_x(mixed_logit);

        int sx = mixed_logit;
        if (sx < -2047) sx = -2047;
        if (sx > 2047) sx = 2047;
        int scaled = (sx + 2048) >> 8; // 0..15
        if (scaled > 15) scaled = 15;
        st.sse_frac = (sx + 2048) & 255;
        size_t base = st.io1 * 17;
        st.sse_idx0 = base + scaled;
        st.sse_idx1 = base + scaled + 1;

        int p0 = peek_prob(sse[st.sse_idx0]);
        int p1 = peek_prob(sse[st.sse_idx1]);
        int sse_p = p0 + (((p1 - p0) * st.sse_frac) >> 8);
        int final_p = (sse_p * 3 + st.mixed_p) >> 2;
        if (final_p < 1) final_p = 1;
        if (final_p > 4095) final_p = 4095;
        return final_p;
    }

    inline void update(const BitState& st, int bit) {
        update_prob(t_o0[st.ctx_bits], bit, 5);
        update_prob(t_o1[st.io1], bit, 4);
        update_prob(t_o2[st.i2], bit, 4);
        update_prob(t_o3[st.i3], bit, 4);
        update_prob(t_o4[st.i4], bit, 4);
        update_prob(t_o6[st.i6], bit, 4);
        update_prob(t_sp[st.isp], bit, 4);
        update_prob(t_wd[st.iwd], bit, 4);

        int err = (bit ? 4096 : 0) - st.mixed_p;
        auto& w = weights[st.mix_ctx];
        for (int k = 0; k < N_MODELS; ++k) {
            int32_t dw = static_cast<int32_t>((static_cast<int64_t>(err) * st.x[k]) >> 17);
            int32_t nw = w[k] + dw;
            if (nw < -16384) nw = -16384;
            if (nw > 16384) nw = 16384;
            w[k] = nw;
        }

        update_prob(sse[st.sse_idx0], bit, 5);
        update_prob(sse[st.sse_idx1], bit, 5);
    }
};

inline ByteVec cm_compress_chunk(const uint8_t* src, size_t len) {
    CmEngine eng;
    RangeEnc enc;
    enc.out.reserve(len / 2 + 64);
    for (size_t i = 0; i < len; ++i) {
        eng.begin_byte(src, i);
        uint8_t b = src[i];
        uint8_t ctx_bits = 1;
        for (int bp = 0; bp < 8; ++bp) {
            CmEngine::BitState st;
            int p = eng.predict(bp, ctx_bits, st);
            int bit = (b >> (7 - bp)) & 1;
            enc.encode(p, bit);
            eng.update(st, bit);
            ctx_bits = static_cast<uint8_t>((ctx_bits << 1) | bit);
        }
        eng.end_byte(b);
    }
    enc.flush();
    return std::move(enc.out);
}

inline ByteVec cm_decompress_chunk(const uint8_t* src, size_t len, size_t orig_len) {
    CmEngine eng;
    RangeDec dec;
    dec.init(src, len);
    ByteVec out(orig_len);
    for (size_t i = 0; i < orig_len; ++i) {
        eng.begin_byte(out.data(), i);
        uint8_t ctx_bits = 1;
        uint8_t b = 0;
        for (int bp = 0; bp < 8; ++bp) {
            CmEngine::BitState st;
            int p = eng.predict(bp, ctx_bits, st);
            int bit = dec.decode(p);
            eng.update(st, bit);
            ctx_bits = static_cast<uint8_t>((ctx_bits << 1) | bit);
            b = static_cast<uint8_t>((b << 1) | bit);
        }
        out[i] = b;
        eng.end_byte(b);
    }
    return out;
}

inline ByteVec cm_parallel_compress(const uint8_t* src, size_t len, int num_chunks_arg = 0) {
    if (len == 0) {
        ByteVec header(16, 0);
        std::memcpy(header.data(), "PRCM", 4);
        return header;
    }
    int num_chunks = num_chunks_arg;
    if (num_chunks <= 0) {
        int max_t = std::max(1, omp_get_max_threads());
        if (len <= 16ULL * 1024 * 1024 && max_t == 1) {
            num_chunks = 1;
        } else {
            size_t tc = 16ULL * 1024 * 1024;
            num_chunks = std::max(1, static_cast<int>((len + tc - 1) / tc));
            if (max_t > 1 && len >= 4ULL * 1024 * 1024) {
                num_chunks = std::min(max_t, std::max(num_chunks, static_cast<int>(len / (4ULL * 1024 * 1024))));
            }
        }
    }
    if (num_chunks < 1) num_chunks = 1;

    std::vector<size_t> chunk_sizes(num_chunks), chunk_offsets(num_chunks);
    size_t base = len / num_chunks, rem = len % num_chunks, off = 0;
    for (int i = 0; i < num_chunks; ++i) {
        chunk_sizes[i] = base + (i < static_cast<int>(rem) ? 1 : 0);
        chunk_offsets[i] = off;
        off += chunk_sizes[i];
    }

    std::vector<ByteVec> comp_chunks(num_chunks);
    #pragma omp parallel for schedule(dynamic, 1)
    for (int i = 0; i < num_chunks; ++i) {
        comp_chunks[i] = cm_compress_chunk(src + chunk_offsets[i], chunk_sizes[i]);
    }

    size_t total_sz = 16 + static_cast<size_t>(num_chunks) * 8;
    for (const auto& c : comp_chunks) total_sz += c.size();
    ByteVec out(total_sz);
    uint8_t* p = out.data();
    std::memcpy(p, "PRCM", 4); p += 4;
    uint64_t orig_sz = static_cast<uint64_t>(len);
    std::memcpy(p, &orig_sz, 8); p += 8;
    uint32_t nc = static_cast<uint32_t>(num_chunks);
    std::memcpy(p, &nc, 4); p += 4;
    for (int i = 0; i < num_chunks; ++i) {
        uint32_t r = static_cast<uint32_t>(chunk_sizes[i]);
        uint32_t c = static_cast<uint32_t>(comp_chunks[i].size());
        std::memcpy(p, &r, 4); p += 4;
        std::memcpy(p, &c, 4); p += 4;
    }
    for (int i = 0; i < num_chunks; ++i) {
        std::memcpy(p, comp_chunks[i].data(), comp_chunks[i].size());
        p += comp_chunks[i].size();
    }
    return out;
}

inline ByteVec cm_parallel_decompress(const uint8_t* src, size_t len) {
    if (len < 16 || std::memcmp(src, "PRCM", 4) != 0) {
        throw std::runtime_error("Invalid PRCM container");
    }
    uint64_t orig_sz = 0;
    uint32_t nc = 0;
    std::memcpy(&orig_sz, src + 4, 8);
    std::memcpy(&nc, src + 12, 4);
    if (orig_sz == 0 || nc == 0) return ByteVec();
    size_t hdr_sz = 16 + static_cast<size_t>(nc) * 8;
    if (len < hdr_sz) throw std::runtime_error("Truncated PRCM header");

    std::vector<uint32_t> raw_lens(nc), comp_lens(nc);
    std::vector<size_t> comp_offs(nc), raw_offs(nc);
    size_t roff = 0, coff = hdr_sz;
    for (uint32_t i = 0; i < nc; ++i) {
        std::memcpy(&raw_lens[i], src + 16 + i * 8, 4);
        std::memcpy(&comp_lens[i], src + 16 + i * 8 + 4, 4);
        raw_offs[i] = roff;
        comp_offs[i] = coff;
        roff += raw_lens[i];
        coff += comp_lens[i];
    }
    if (roff != orig_sz || coff > len) throw std::runtime_error("Invalid PRCM chunk table");

    ByteVec out(orig_sz);
    #pragma omp parallel for schedule(dynamic, 1)
    for (int i = 0; i < static_cast<int>(nc); ++i) {
        ByteVec dec = cm_decompress_chunk(src + comp_offs[i], comp_lens[i], raw_lens[i]);
        std::memcpy(out.data() + raw_offs[i], dec.data(), raw_lens[i]);
    }
    return out;
}

} // namespace prism::cm
