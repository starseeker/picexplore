// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-iw44)
#include "djvu_iw44.h"
#include "djvu_zp.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace djvu {
namespace {

constexpr std::pair<size_t, size_t> BAND_BUCKETS[10] = {
    {0, 0}, {1, 1}, {2, 2}, {3, 3}, {4, 7},
    {8, 11}, {12, 15}, {16, 31}, {32, 47}, {48, 63}
};

constexpr std::array<uint32_t, 16> QUANT_LO_INIT = {
    0x004000, 0x008000, 0x008000, 0x010000, 0x010000, 0x010000, 0x010000, 0x010000,
    0x010000, 0x010000, 0x010000, 0x010000, 0x020000, 0x020000, 0x020000, 0x020000
};

constexpr std::array<uint32_t, 10> QUANT_HI_INIT = {
    0, 0x020000, 0x020000, 0x040000, 0x040000, 0x040000, 0x080000, 0x040000, 0x040000, 0x080000
};

constexpr uint8_t FLAG_ZERO   = 1;
constexpr uint8_t FLAG_ACTIVE = 2;
constexpr uint8_t FLAG_NEW    = 4;
constexpr uint8_t FLAG_UNK    = 8;

constexpr uint8_t zigzag_row(size_t i) {
    return static_cast<uint8_t>((((i >> 1) & 1u) * 16u) + (((i >> 3) & 1u) * 8u) +
                                (((i >> 5) & 1u) * 4u) + (((i >> 7) & 1u) * 2u) +
                                ((i >> 9) & 1u));
}

constexpr uint8_t zigzag_col(size_t i) {
    return static_cast<uint8_t>(((i & 1u) * 16u) + (((i >> 2) & 1u) * 8u) +
                                (((i >> 4) & 1u) * 4u) + (((i >> 6) & 1u) * 2u) +
                                ((i >> 8) & 1u));
}

struct ZigzagTables {
    std::array<uint16_t, 1024> inv{};
    std::array<uint8_t, 256>   inv_sub2{};
    std::array<uint8_t, 64>    inv_sub4{};
    std::array<uint8_t, 16>    inv_sub8{};

    ZigzagTables() {
        for (size_t i = 0; i < 1024; ++i) {
            inv[static_cast<size_t>(zigzag_row(i)) * 32u + zigzag_col(i)] = static_cast<uint16_t>(i);
        }
        for (size_t i = 0; i < 256; ++i) {
            inv_sub2[static_cast<size_t>(zigzag_row(i) >> 1) * 16u + (zigzag_col(i) >> 1)] = static_cast<uint8_t>(i);
        }
        for (size_t i = 0; i < 64; ++i) {
            inv_sub4[static_cast<size_t>(zigzag_row(i) >> 2) * 8u + (zigzag_col(i) >> 2)] = static_cast<uint8_t>(i);
        }
        for (size_t i = 0; i < 16; ++i) {
            inv_sub8[static_cast<size_t>(zigzag_row(i) >> 3) * 4u + (zigzag_col(i) >> 3)] = static_cast<uint8_t>(i);
        }
    }
};

const ZigzagTables& zigzag_tables() {
    static const ZigzagTables tbl;
    return tbl;
}

inline int32_t normalize_coef(int16_t val) {
    const int32_t v = (static_cast<int32_t>(val) + 32) >> 6;
    return std::max<int32_t>(-128, std::min<int32_t>(127, v));
}

inline uint8_t clamp_u8(int32_t v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

inline size_t div_ceil(size_t a, size_t b) {
    return (a + b - 1u) / b;
}

inline bool is_pow2_sub(size_t s) {
    return s == 2u || s == 4u || s == 8u;
}

inline uint32_t ctz_size(size_t v) {
    uint32_t n = 0;
    while ((v & 1u) == 0u && v != 0u) {
        v >>= 1;
        ++n;
    }
    return n;
}

struct FlatPlane {
    std::vector<int16_t> data;
    size_t stride = 0;
};

void inverse_wavelet_transform_from(FlatPlane& plane, size_t width, size_t height,
                                    size_t subsample, size_t start_scale) {
    if (width == 0 || height == 0) return;
    const size_t stride = plane.stride;
    int16_t* data = plane.data.data();

    size_t s = start_scale;
    uint32_t sd = ctz_size(start_scale);

    std::vector<int32_t> st0(width, 0);
    std::vector<int32_t> st1(width, 0);
    std::vector<int32_t> st2(width, 0);

    while (s >= subsample) {
        // 1. Column pass (transposed over active columns 0, s, 2s, ...)
        {
            const size_t kmax = (height - 1u) >> sd;
            const size_t border = (kmax >= 3u) ? (kmax - 3u) : 0u;
            const size_t num_cols = div_ceil(width, s);

            // Lifting (even rows)
            std::fill(st0.begin(), st0.begin() + static_cast<ptrdiff_t>(num_cols), 0);
            std::fill(st1.begin(), st1.begin() + static_cast<ptrdiff_t>(num_cols), 0);
            if (kmax >= 1u) {
                const size_t off = (static_cast<size_t>(1u) << sd) * stride;
                for (size_t ci = 0; ci < num_cols; ++ci) {
                    st2[ci] = data[off + ci * s];
                }
            } else {
                std::fill(st2.begin(), st2.begin() + static_cast<ptrdiff_t>(num_cols), 0);
            }

            size_t k = 0;
            while (k + 3u <= kmax) {
                const size_t k_off = (k << sd) * stride;
                const size_t n3_off = ((k + 3u) << sd) * stride;
                for (size_t ci = 0; ci < num_cols; ++ci) {
                    const int32_t p3 = st0[ci];
                    const int32_t p1 = st1[ci];
                    const int32_t n1 = st2[ci];
                    const int32_t n3 = data[n3_off + ci * s];
                    const int32_t a = p1 + n1;
                    const size_t idx = k_off + ci * s;
                    data[idx] = static_cast<int16_t>(
                        static_cast<int32_t>(data[idx]) - ((a * 9 - (p3 + n3) + 16) >> 5));
                    st0[ci] = p1;
                    st1[ci] = n1;
                    st2[ci] = n3;
                }
                k += 2u;
            }
            while (k <= kmax) {
                const size_t k_off = (k << sd) * stride;
                for (size_t ci = 0; ci < num_cols; ++ci) {
                    const int32_t p3 = st0[ci];
                    const int32_t p1 = st1[ci];
                    const int32_t n1 = st2[ci];
                    const int32_t a = p1 + n1;
                    const size_t idx = k_off + ci * s;
                    data[idx] = static_cast<int16_t>(
                        static_cast<int32_t>(data[idx]) - ((a * 9 - p3 + 16) >> 5));
                    st0[ci] = p1;
                    st1[ci] = n1;
                    st2[ci] = 0;
                }
                k += 2u;
            }

            // Prediction (odd rows)
            if (kmax >= 1u) {
                const size_t km1_off = 0;
                const size_t k1_off = (static_cast<size_t>(1u) << sd) * stride;
                if (2u <= kmax) {
                    const size_t kp1_off = (static_cast<size_t>(2u) << sd) * stride;
                    for (size_t ci = 0; ci < num_cols; ++ci) {
                        const int32_t p = data[km1_off + ci * s];
                        const int32_t n = data[kp1_off + ci * s];
                        const size_t idx = k1_off + ci * s;
                        data[idx] = static_cast<int16_t>(static_cast<int32_t>(data[idx]) + ((p + n + 1) >> 1));
                        st0[ci] = p;
                        st1[ci] = n;
                    }
                } else {
                    for (size_t ci = 0; ci < num_cols; ++ci) {
                        const int32_t p = data[km1_off + ci * s];
                        const size_t idx = k1_off + ci * s;
                        data[idx] = static_cast<int16_t>(static_cast<int32_t>(data[idx]) + p);
                        st0[ci] = p;
                        st1[ci] = 0;
                    }
                }

                if (kmax >= 4u) {
                    const size_t off = (static_cast<size_t>(4u) << sd) * stride;
                    for (size_t ci = 0; ci < num_cols; ++ci) {
                        st2[ci] = data[off + ci * s];
                    }
                } else {
                    std::fill(st2.begin(), st2.begin() + static_cast<ptrdiff_t>(num_cols), 0);
                }

                size_t ko = 3u;
                while (ko <= border) {
                    const size_t k_off = (ko << sd) * stride;
                    const size_t n3_off = ((ko + 3u) << sd) * stride;
                    for (size_t ci = 0; ci < num_cols; ++ci) {
                        const int32_t p3 = st0[ci];
                        const int32_t p1 = st1[ci];
                        const int32_t n1 = st2[ci];
                        const int32_t n3 = data[n3_off + ci * s];
                        const int32_t a = p1 + n1;
                        const size_t idx = k_off + ci * s;
                        data[idx] = static_cast<int16_t>(
                            static_cast<int32_t>(data[idx]) + ((a * 9 - (p3 + n3) + 8) >> 4));
                        st0[ci] = p1;
                        st1[ci] = n1;
                        st2[ci] = n3;
                    }
                    ko += 2u;
                }

                while (ko <= kmax) {
                    const size_t k_off = (ko << sd) * stride;
                    if (ko < kmax) {
                        for (size_t ci = 0; ci < num_cols; ++ci) {
                            const int32_t p = st1[ci];
                            const int32_t n = st2[ci];
                            const size_t idx = k_off + ci * s;
                            data[idx] = static_cast<int16_t>(
                                static_cast<int32_t>(data[idx]) + ((p + n + 1) >> 1));
                            st1[ci] = n;
                            st2[ci] = 0;
                        }
                    } else {
                        for (size_t ci = 0; ci < num_cols; ++ci) {
                            const int32_t p = st1[ci];
                            const size_t idx = k_off + ci * s;
                            data[idx] = static_cast<int16_t>(static_cast<int32_t>(data[idx]) + p);
                            st1[ci] = st2[ci];
                            st2[ci] = 0;
                        }
                    }
                    ko += 2u;
                }
            }
        }

        // 2. Row pass (over active rows 0, s, 2s, ...)
        {
            const size_t kmax = (width - 1u) >> sd;
            const size_t border = (kmax >= 3u) ? (kmax - 3u) : 0u;
            for (size_t row = 0; row < height; row += s) {
                int16_t* rptr = data + row * stride;

                // Lifting (even samples)
                int32_t prev1 = 0;
                int32_t next1 = 0;
                int32_t next3 = (kmax >= 1u) ? static_cast<int32_t>(rptr[static_cast<size_t>(1u) << sd]) : 0;
                int32_t prev3 = 0;
                size_t k = 0;
                while (k <= kmax) {
                    prev3 = prev1;
                    prev1 = next1;
                    next1 = next3;
                    if (k + 3u <= kmax) {
                        next3 = rptr[(k + 3u) << sd];
                    } else if (k == 2u || k == 4u) {
                        // Matches DjVuLibre filter_bh boundary preservation.
                        next3 = next1;
                    } else {
                        next3 = 0;
                    }
                    const int32_t a = prev1 + next1;
                    const int32_t c = prev3 + next3;
                    const size_t idx = k << sd;
                    rptr[idx] = static_cast<int16_t>(
                        static_cast<int32_t>(rptr[idx]) - ((a * 9 - c + 16) >> 5));
                    k += 2u;
                }

                // Prediction (odd samples)
                if (kmax >= 1u) {
                    size_t ko = 1u;
                    prev1 = rptr[0];
                    if (ko < kmax) {
                        next1 = rptr[static_cast<size_t>(2u) << sd];
                        const size_t idx = ko << sd;
                        rptr[idx] = static_cast<int16_t>(
                            static_cast<int32_t>(rptr[idx]) + ((prev1 + next1 + 1) >> 1));
                    } else {
                        const size_t idx = ko << sd;
                        rptr[idx] = static_cast<int16_t>(static_cast<int32_t>(rptr[idx]) + prev1);
                    }
                    next3 = (kmax >= 4u) ? static_cast<int32_t>(rptr[static_cast<size_t>(4u) << sd]) : 0;

                    ko = 3u;
                    while (ko <= border) {
                        prev3 = prev1;
                        prev1 = next1;
                        next1 = next3;
                        next3 = rptr[(ko + 3u) << sd];
                        const int32_t a = prev1 + next1;
                        const size_t idx = ko << sd;
                        rptr[idx] = static_cast<int16_t>(
                            static_cast<int32_t>(rptr[idx]) + ((a * 9 - (prev3 + next3) + 8) >> 4));
                        ko += 2u;
                    }

                    while (ko <= kmax) {
                        prev1 = next1;
                        next1 = next3;
                        next3 = 0;
                        const size_t idx = ko << sd;
                        if (ko < kmax) {
                            rptr[idx] = static_cast<int16_t>(
                                static_cast<int32_t>(rptr[idx]) + ((prev1 + next1 + 1) >> 1));
                        } else {
                            rptr[idx] = static_cast<int16_t>(static_cast<int32_t>(rptr[idx]) + prev1);
                        }
                        ko += 2u;
                    }
                }
            }
        }

        s >>= 1;
        if (sd > 0u) --sd;
    }
}

struct CoefBlock {
    std::array<int16_t, 16> lo{};
    std::vector<int16_t> hi; // buckets 1..n (always multiple of 16)

    inline int16_t coef(size_t i) const {
        if (i < 16u) return lo[i];
        const size_t off = i - 16u;
        return (off < hi.size()) ? hi[off] : static_cast<int16_t>(0);
    }

    inline const int16_t* bucket_ptr(size_t b) const {
        static const int16_t ZERO_BUCKET[16] = {};
        if (b == 0u) return lo.data();
        const size_t off = (b - 1u) * 16u;
        return (off + 16u <= hi.size()) ? (hi.data() + off) : ZERO_BUCKET;
    }

    inline int16_t* bucket_mut_if_present(size_t b) {
        if (b == 0u) return lo.data();
        const size_t off = (b - 1u) * 16u;
        return (off + 16u <= hi.size()) ? (hi.data() + off) : nullptr;
    }

    inline int16_t* bucket_mut_grow(size_t b, size_t band_top) {
        if (b == 0u) return lo.data();
        const size_t need = band_top * 16u;
        if (hi.size() < need) hi.resize(need, 0);
        return hi.data() + (b - 1u) * 16u;
    }

    inline void materialize(int16_t* out, size_t n) const {
        const size_t lo_n = std::min<size_t>(n, 16u);
        std::memcpy(out, lo.data(), lo_n * sizeof(int16_t));
        if (n > 16u) {
            const size_t hi_n = std::min<size_t>(hi.size(), n - 16u);
            if (hi_n > 0u) std::memcpy(out + 16u, hi.data(), hi_n * sizeof(int16_t));
            if (16u + hi_n < n) {
                std::memset(out + 16u + hi_n, 0, (n - 16u - hi_n) * sizeof(int16_t));
            }
        }
    }
};

} // namespace

struct Iw44Image::PlaneDecoder {
    size_t width = 0;
    size_t height = 0;
    size_t block_cols = 0;
    std::vector<CoefBlock> blocks;
    std::array<uint32_t, 16> quant_lo = QUANT_LO_INIT;
    std::array<uint32_t, 10> quant_hi = QUANT_HI_INIT;
    size_t curband = 0;

    uint8_t ctx_decode_bucket = 0;
    std::array<uint8_t, 80> ctx_decode_coef{};
    std::array<uint8_t, 16> ctx_activate_coef{};
    uint8_t ctx_increase_coef = 0;

    uint8_t coeffstate[16][16]{};
    uint8_t bucketstate[16]{};
    uint8_t bbstate = 0;

    PlaneDecoder(size_t w, size_t h)
        : width(w), height(h), block_cols(div_ceil(w, 32u)),
          blocks(block_cols * div_ceil(h, 32u)) {}

    bool is_null_slice() {
        if (curband == 0u) {
            bool is_null = true;
            for (size_t i = 0; i < 16u; ++i) {
                const uint32_t threshold = quant_lo[i];
                coeffstate[0][i] = FLAG_ZERO;
                if (threshold > 0u && threshold < 0x8000u) {
                    coeffstate[0][i] = FLAG_UNK;
                    is_null = false;
                }
            }
            return is_null;
        }
        const uint32_t threshold = quant_hi[curband];
        return !(threshold > 0u && threshold < 0x8000u);
    }

    void preliminary_flag_computation(size_t block_idx) {
        bbstate = 0;
        const auto [from, to] = BAND_BUCKETS[curband];
        const CoefBlock& blk = blocks[block_idx];
        if (curband != 0u) {
            for (size_t j = from, boff = 0; j <= to; ++j, ++boff) {
                const int16_t* coefs = blk.bucket_ptr(j);
                uint8_t bs = 0;
                for (size_t k = 0; k < 16u; ++k) {
                    const uint8_t f = (coefs[k] == 0) ? FLAG_UNK : FLAG_ACTIVE;
                    coeffstate[boff][k] = f;
                    bs |= f;
                }
                bucketstate[boff] = bs;
                bbstate |= bs;
            }
        } else {
            const int16_t* coefs = blk.bucket_ptr(0u);
            uint8_t bs = 0;
            for (size_t k = 0; k < 16u; ++k) {
                if (coeffstate[0][k] != FLAG_ZERO) {
                    coeffstate[0][k] = (coefs[k] == 0) ? FLAG_UNK : FLAG_ACTIVE;
                }
                bs |= coeffstate[0][k];
            }
            bucketstate[0] = bs;
            bbstate |= bs;
        }
    }

    bool block_band_decoding_pass(ZpDecoder& zp) {
        const auto [from, to] = BAND_BUCKETS[curband];
        const size_t bcount = to - from + 1u;
        const bool mark_new = (bcount < 16u) ||
                              ((bbstate & FLAG_ACTIVE) != 0u) ||
                              (((bbstate & FLAG_UNK) != 0u) && zp.decode_bit(ctx_decode_bucket));
        if (mark_new) bbstate |= FLAG_NEW;
        return (bbstate & FLAG_NEW) != 0u;
    }

    bool bucket_decoding_pass(ZpDecoder& zp, size_t block_idx) {
        const auto [from, to] = BAND_BUCKETS[curband];
        const CoefBlock& blk = blocks[block_idx];
        bool any_new = false;
        for (size_t i = from, boff = 0; i <= to; ++i, ++boff) {
            if ((bucketstate[boff] & FLAG_UNK) == 0u) continue;
            size_t n = 0;
            if (curband != 0u) {
                const size_t t = 4u * i;
                for (size_t j = t; j < t + 4u; ++j) {
                    if (blk.coef(j) != 0) ++n;
                }
                if (n == 4u) n = 3u;
            }
            if ((bbstate & FLAG_ACTIVE) != 0u) n |= 4u;
            if (zp.decode_bit(ctx_decode_coef[n + curband * 8u])) {
                bucketstate[boff] |= FLAG_NEW;
                any_new = true;
            }
        }
        return any_new;
    }

    void newly_active_coefficient_decoding_pass(ZpDecoder& zp, size_t block_idx) {
        const auto [from, to] = BAND_BUCKETS[curband];
        uint32_t step = quant_hi[curband];
        CoefBlock& blk = blocks[block_idx];
        for (size_t i = from, boff = 0; i <= to; ++i, ++boff) {
            if ((bucketstate[boff] & FLAG_NEW) == 0u) continue;
            const size_t shift = ((bucketstate[boff] & FLAG_ACTIVE) != 0u) ? 8u : 0u;
            size_t np = 0;
            for (size_t k = 0; k < 16u; ++k) {
                if ((coeffstate[boff][k] & FLAG_UNK) != 0u) ++np;
            }
            for (size_t j = 0; j < 16u; ++j) {
                if ((coeffstate[boff][j] & FLAG_UNK) != 0u) {
                    const size_t ip = std::min<size_t>(np, 7u);
                    if (zp.decode_bit(ctx_activate_coef[shift + ip])) {
                        const int32_t sign = zp.decode_passthrough_iw44() ? -1 : 1;
                        np = 0;
                        if (curband == 0u) step = quant_lo[j];
                        const int32_t s = static_cast<int32_t>(step);
                        const int32_t val = sign * (s + (s >> 1) - (s >> 3));
                        blk.bucket_mut_grow(i, to)[j] = static_cast<int16_t>(val);
                    }
                    if (np > 0u) --np;
                }
            }
        }
    }

    void previously_active_coefficient_decoding_pass(ZpDecoder& zp, size_t block_idx) {
        const auto [from, to] = BAND_BUCKETS[curband];
        uint32_t step = quant_hi[curband];
        CoefBlock& blk = blocks[block_idx];
        for (size_t i = from, boff = 0; i <= to; ++i, ++boff) {
            int16_t* bucket = blk.bucket_mut_if_present(i);
            if (!bucket) continue;
            const uint8_t* flags = coeffstate[boff];
            for (size_t j = 0; j < 16u; ++j) {
                if ((flags[j] & FLAG_ACTIVE) != 0u) {
                    if (curband == 0u) step = quant_lo[j];
                    const int16_t coef = bucket[j];
                    int32_t abs_coef = (coef < 0) ? -static_cast<int32_t>(coef) : static_cast<int32_t>(coef);
                    const int32_t s = static_cast<int32_t>(step);
                    bool des = false;
                    if (abs_coef <= 3 * s) {
                        des = zp.decode_bit(ctx_increase_coef);
                        abs_coef += s >> 2;
                    } else {
                        des = zp.decode_passthrough_iw44();
                    }
                    if (des) {
                        abs_coef += s >> 1;
                    } else {
                        abs_coef += -s + (s >> 1);
                    }
                    bucket[j] = static_cast<int16_t>((coef < 0) ? -abs_coef : abs_coef);
                }
            }
        }
    }

    void finish_slice() {
        quant_hi[curband] >>= 1;
        if (curband == 0u) {
            for (uint32_t& q : quant_lo) q >>= 1;
        }
        ++curband;
        if (curband == 10u) curband = 0u;
    }

    void decode_slice(ZpDecoder& zp) {
        if (!is_null_slice()) {
            for (size_t b = 0; b < blocks.size(); ++b) {
                preliminary_flag_computation(b);
                if (block_band_decoding_pass(zp) && bucket_decoding_pass(zp, b)) {
                    newly_active_coefficient_decoding_pass(zp, b);
                }
                if ((bbstate & FLAG_ACTIVE) != 0u) {
                    previously_active_coefficient_decoding_pass(zp, b);
                }
            }
        }
        finish_slice();
    }

    FlatPlane reconstruct(size_t subsample) const {
        const auto& zz = zigzag_tables();
        const size_t block_rows = div_ceil(height, 32u);

        if (is_pow2_sub(subsample)) {
            const size_t sub_block = 32u / subsample;
            const size_t compact_stride = block_cols * sub_block;
            const size_t compact_rows = block_rows * sub_block;
            const size_t compact_w = div_ceil(width, subsample);
            const size_t compact_h = div_ceil(height, subsample);

            FlatPlane plane;
            plane.stride = compact_stride;
            plane.data.resize(compact_stride * compact_rows);

            const uint8_t* compact_inv = (subsample == 2u) ? zz.inv_sub2.data()
                                       : (subsample == 4u) ? zz.inv_sub4.data()
                                                           : zz.inv_sub8.data();
            int16_t prefix[256];
            for (size_t r = 0; r < block_rows; ++r) {
                for (size_t c = 0; c < block_cols; ++c) {
                    blocks[r * block_cols + c].materialize(prefix, sub_block * sub_block);
                    const size_t base_row = r * sub_block;
                    const size_t base_col = c * sub_block;
                    for (size_t row = 0; row < sub_block; ++row) {
                        int16_t* dst = plane.data.data() + (base_row + row) * compact_stride + base_col;
                        const uint8_t* inv = compact_inv + row * sub_block;
                        for (size_t col = 0; col < sub_block; ++col) {
                            dst[col] = prefix[inv[col]];
                        }
                    }
                }
            }
            inverse_wavelet_transform_from(plane, compact_w, compact_h, 1u, 16u / subsample);
            return plane;
        }

        const size_t full_w = block_cols * 32u;
        const size_t full_h = block_rows * 32u;
        FlatPlane plane;
        plane.stride = full_w;
        plane.data.resize(full_w * full_h);

        int16_t full[1024];
        for (size_t r = 0; r < block_rows; ++r) {
            for (size_t c = 0; c < block_cols; ++c) {
                blocks[r * block_cols + c].materialize(full, 1024u);
                const size_t row_base = r * 32u;
                const size_t col_base = c * 32u;
                for (size_t row = 0; row < 32u; ++row) {
                    int16_t* dst = plane.data.data() + (row_base + row) * full_w + col_base;
                    const uint16_t* inv = zz.inv.data() + row * 32u;
                    for (size_t col = 0; col < 32u; ++col) {
                        dst[col] = full[inv[col]];
                    }
                }
            }
        }
        inverse_wavelet_transform_from(plane, width, height, subsample, 16u);
        return plane;
    }

    // Reconstruct a vertical slice of blocks [first_block, last_block) at sub = 1 or 2.
    FlatPlane reconstruct_window(size_t first_block, size_t last_block, size_t sub) const {
        const auto& zz = zigzag_tables();
        const size_t block_rows = div_ceil(height, 32u);
        const size_t clamped_last = std::min(last_block, block_rows);
        const size_t side = 32u / sub;
        const size_t stride = block_cols * side;
        const size_t band_rows = (clamped_last - first_block) * side;

        FlatPlane plane;
        plane.stride = stride;
        plane.data.resize(stride * band_rows);

        int16_t full[1024];
        const size_t block_elems = side * side;
        for (size_t r = first_block; r < clamped_last; ++r) {
            for (size_t c = 0; c < block_cols; ++c) {
                blocks[r * block_cols + c].materialize(full, block_elems);
                const size_t row_base = (r - first_block) * side;
                const size_t col_base = c * side;
                if (sub == 1u) {
                    for (size_t row = 0; row < 32u; ++row) {
                        int16_t* dst = plane.data.data() + (row_base + row) * stride + col_base;
                        const uint16_t* inv = zz.inv.data() + row * 32u;
                        for (size_t col = 0; col < 32u; ++col) {
                            dst[col] = full[inv[col]];
                        }
                    }
                } else {
                    for (size_t row = 0; row < 16u; ++row) {
                        int16_t* dst = plane.data.data() + (row_base + row) * stride + col_base;
                        const uint8_t* inv = zz.inv_sub2.data() + row * 16u;
                        for (size_t col = 0; col < 16u; ++col) {
                            dst[col] = full[inv[col]];
                        }
                    }
                }
            }
        }

        const size_t logical_h = (clamped_last == block_rows)
            ? (div_ceil(height, sub) - first_block * side)
            : band_rows;
        const size_t logical_w = div_ceil(width, sub);
        inverse_wavelet_transform_from(plane, logical_w, logical_h, 1u, 16u / sub);
        return plane;
    }
};

Iw44Image::Iw44Image() = default;
Iw44Image::~Iw44Image() = default;
Iw44Image::Iw44Image(Iw44Image&&) noexcept = default;
Iw44Image& Iw44Image::operator=(Iw44Image&&) noexcept = default;

bool Iw44Image::decode_chunk(const uint8_t* data, size_t size,
                             const std::atomic<bool>* cancelled) {
    if (!data || size < 2u) return false;
    const uint8_t serial = data[0];
    const uint8_t slices = data[1];

    if (y_ && static_cast<uint32_t>(serial) != next_serial_) {
        return false;
    }

    size_t payload_start = 2u;
    if (serial == 0u) {
        if (size < 9u) return false;
        const uint8_t majver = data[2];
        const uint8_t minor = data[3];
        const bool is_grayscale = (majver >> 7) != 0u;
        const uint16_t w = read_u16_be(data + 4);
        const uint16_t h = read_u16_be(data + 6);
        const uint8_t delay_byte = data[8];
        const uint8_t delay = (minor >= 2u) ? static_cast<uint8_t>(delay_byte & 127u) : 0u;
        const bool chroma_half = (minor >= 2u) && ((delay_byte & 0x80u) == 0u);

        if (w == 0u || h == 0u) return false;
        if (static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > RgbImage::MAX_PIXELS) {
            return false;
        }

        width_ = w;
        height_ = h;
        is_color_ = !is_grayscale;
        delay_ = delay;
        chroma_half_ = is_color_ && chroma_half;
        cslice_ = 0;
        y_ = std::make_unique<PlaneDecoder>(w, h);
        if (is_color_) {
            cb_ = std::make_unique<PlaneDecoder>(w, h);
            cr_ = std::make_unique<PlaneDecoder>(w, h);
        } else {
            cb_.reset();
            cr_.reset();
        }
        payload_start = 9u;
    } else if (!y_) {
        return false;
    }

    const uint8_t* raw_zp = data + payload_start;
    const size_t raw_len = size - payload_start;
    uint8_t padded[2] = {0xFFu, 0xFFu};
    ZpDecoder zp;
    if (raw_len >= 2u) {
        if (!zp.init(raw_zp, raw_len)) return false;
    } else {
        if (raw_len == 1u) padded[0] = raw_zp[0];
        if (!zp.init(padded, 2u)) return false;
    }

    for (uint8_t s = 0; s < slices; ++s) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        ++cslice_;
        y_->decode_slice(zp);
        if (is_color_ && cslice_ > delay_) {
            if (cb_) cb_->decode_slice(zp);
            if (cr_) cr_->decode_slice(zp);
        }
    }

    next_serial_ = static_cast<uint32_t>(serial) + 1u;
    return true;
}

bool Iw44Image::to_rgb(RgbImage& out, uint32_t subsample,
                       const std::atomic<bool>* cancelled) const {
    if (!y_ || subsample == 0u) return false;
    const size_t sub = subsample;
    const uint32_t w = static_cast<uint32_t>(div_ceil(width_, sub));
    const uint32_t h = static_cast<uint32_t>(div_ceil(height_, sub));
    if (!out.allocate(w, h, 255, 255, 255)) return false;

    const bool compact = is_pow2_sub(sub);

    if (is_color_) {
        if (!cb_ || !cr_) return false;
        const size_t chroma_sub = (chroma_half_ && sub == 1u) ? 2u : sub;
        const FlatPlane yp = y_->reconstruct(sub);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const FlatPlane cbp = cb_->reconstruct(chroma_sub);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const FlatPlane crp = cr_->reconstruct(chroma_sub);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

        for (uint32_t row = 0; row < h; ++row) {
            const uint32_t out_row = h - 1u - row; // DjVu rows are bottom-to-top
            uint8_t* dst = out.rgb.data() + static_cast<size_t>(out_row) * w * 3u;
            const size_t y_row = (sub == 1u || compact) ? row : (static_cast<size_t>(row) * sub);
            const int16_t* yr = yp.data.data() + y_row * yp.stride;

            if (sub == 1u && chroma_half_) {
                const int16_t* cbr = cbp.data.data() + (static_cast<size_t>(row) / 2u) * cbp.stride;
                const int16_t* crr = crp.data.data() + (static_cast<size_t>(row) / 2u) * crp.stride;
                for (uint32_t col = 0; col < w; ++col) {
                    const int32_t yv = normalize_coef(yr[col]);
                    const int32_t bv = normalize_coef(cbr[col >> 1]);
                    const int32_t rv = normalize_coef(crr[col >> 1]);
                    const int32_t t2 = rv + (rv >> 1);
                    const int32_t t3 = yv + 128 - (bv >> 2);
                    dst[col * 3u + 0u] = clamp_u8(yv + 128 + t2);
                    dst[col * 3u + 1u] = clamp_u8(t3 - (t2 >> 1));
                    dst[col * 3u + 2u] = clamp_u8(t3 + bv * 2);
                }
            } else if (sub == 1u || compact) {
                const int16_t* cbr = cbp.data.data() + static_cast<size_t>(row) * cbp.stride;
                const int16_t* crr = crp.data.data() + static_cast<size_t>(row) * crp.stride;
                for (uint32_t col = 0; col < w; ++col) {
                    const int32_t yv = normalize_coef(yr[col]);
                    const int32_t bv = normalize_coef(cbr[col]);
                    const int32_t rv = normalize_coef(crr[col]);
                    const int32_t t2 = rv + (rv >> 1);
                    const int32_t t3 = yv + 128 - (bv >> 2);
                    dst[col * 3u + 0u] = clamp_u8(yv + 128 + t2);
                    dst[col * 3u + 1u] = clamp_u8(t3 - (t2 >> 1));
                    dst[col * 3u + 2u] = clamp_u8(t3 + bv * 2);
                }
            } else {
                const int16_t* cbr = cbp.data.data() + (static_cast<size_t>(row) * sub) * cbp.stride;
                const int16_t* crr = crp.data.data() + (static_cast<size_t>(row) * sub) * crp.stride;
                for (uint32_t col = 0; col < w; ++col) {
                    const size_t sc = static_cast<size_t>(col) * sub;
                    const int32_t yv = normalize_coef(yr[sc]);
                    const int32_t bv = normalize_coef(cbr[sc]);
                    const int32_t rv = normalize_coef(crr[sc]);
                    const int32_t t2 = rv + (rv >> 1);
                    const int32_t t3 = yv + 128 - (bv >> 2);
                    dst[col * 3u + 0u] = clamp_u8(yv + 128 + t2);
                    dst[col * 3u + 1u] = clamp_u8(t3 - (t2 >> 1));
                    dst[col * 3u + 2u] = clamp_u8(t3 + bv * 2);
                }
            }
        }
        return true;
    }

    // Grayscale (Y plane only): DjVu luma 0 -> 127, -128 -> 255 (white), +127 -> 0 (black)
    const FlatPlane yp = y_->reconstruct(sub);
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    for (uint32_t row = 0; row < h; ++row) {
        const uint32_t out_row = h - 1u - row;
        uint8_t* dst = out.rgb.data() + static_cast<size_t>(out_row) * w * 3u;
        const size_t y_row = (sub == 1u || compact) ? row : (static_cast<size_t>(row) * sub);
        const int16_t* yr = yp.data.data() + y_row * yp.stride;
        for (uint32_t col = 0; col < w; ++col) {
            const size_t sc = (sub == 1u || compact) ? col : (static_cast<size_t>(col) * sub);
            const uint8_t gray = clamp_u8(127 - normalize_coef(yr[sc]));
            dst[col * 3u + 0u] = gray;
            dst[col * 3u + 1u] = gray;
            dst[col * 3u + 2u] = gray;
        }
    }
    return true;
}

bool Iw44Image::to_rgb_band(uint32_t top_y_start, uint32_t top_y_end,
                            std::vector<uint8_t>& rgb_out,
                            const std::atomic<bool>* cancelled) const {
    if (!y_ || width_ == 0u || height_ == 0u) return false;
    if (top_y_start >= height_) return false;
    const uint32_t y_end = std::min(top_y_end, height_);
    if (y_end <= top_y_start) return false;

    const uint32_t out_rows = y_end - top_y_start;
    rgb_out.resize(static_cast<size_t>(out_rows) * width_ * 3u);

    // DjVu rows are bottom-to-top: top_y in [top_y_start, y_end) -> bt_row in [bt_start, bt_end)
    const size_t bt_start = height_ - y_end;
    const size_t bt_end = height_ - top_y_start;
    const size_t block_rows = div_ceil(height_, 32u);
    constexpr size_t BAND_HALO_BLOCKS = 8u;
    const size_t req_first = bt_start / 32u;
    const size_t req_last = div_ceil(bt_end, 32u);
    const size_t win_first = (req_first > BAND_HALO_BLOCKS) ? (req_first - BAND_HALO_BLOCKS) : 0u;
    const size_t win_last = std::min(block_rows, req_last + BAND_HALO_BLOCKS);
    const size_t y_row_origin = win_first * 32u;

    const FlatPlane yp = y_->reconstruct_window(win_first, win_last, 1u);
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    if (is_color_) {
        if (!cb_ || !cr_) return false;
        const size_t chroma_sub = chroma_half_ ? 2u : 1u;
        const size_t chroma_origin = win_first * (32u / chroma_sub);
        const FlatPlane cbp = cb_->reconstruct_window(win_first, win_last, chroma_sub);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const FlatPlane crp = cr_->reconstruct_window(win_first, win_last, chroma_sub);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

        for (uint32_t i = 0; i < out_rows; ++i) {
            const uint32_t top_y = top_y_start + i;
            const size_t bt_row = height_ - 1u - top_y;
            const size_t local_y = bt_row - y_row_origin;
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(i) * width_ * 3u;
            const int16_t* yr = yp.data.data() + local_y * yp.stride;

            if (chroma_half_) {
                const size_t local_c = (bt_row / 2u) - chroma_origin;
                const int16_t* cbr = cbp.data.data() + local_c * cbp.stride;
                const int16_t* crr = crp.data.data() + local_c * crp.stride;
                for (uint32_t col = 0; col < width_; ++col) {
                    const int32_t yv = normalize_coef(yr[col]);
                    const int32_t bv = normalize_coef(cbr[col >> 1]);
                    const int32_t rv = normalize_coef(crr[col >> 1]);
                    const int32_t t2 = rv + (rv >> 1);
                    const int32_t t3 = yv + 128 - (bv >> 2);
                    dst[col * 3u + 0u] = clamp_u8(yv + 128 + t2);
                    dst[col * 3u + 1u] = clamp_u8(t3 - (t2 >> 1));
                    dst[col * 3u + 2u] = clamp_u8(t3 + bv * 2);
                }
            } else {
                const int16_t* cbr = cbp.data.data() + local_y * cbp.stride;
                const int16_t* crr = crp.data.data() + local_y * crp.stride;
                for (uint32_t col = 0; col < width_; ++col) {
                    const int32_t yv = normalize_coef(yr[col]);
                    const int32_t bv = normalize_coef(cbr[col]);
                    const int32_t rv = normalize_coef(crr[col]);
                    const int32_t t2 = rv + (rv >> 1);
                    const int32_t t3 = yv + 128 - (bv >> 2);
                    dst[col * 3u + 0u] = clamp_u8(yv + 128 + t2);
                    dst[col * 3u + 1u] = clamp_u8(t3 - (t2 >> 1));
                    dst[col * 3u + 2u] = clamp_u8(t3 + bv * 2);
                }
            }
        }
        return true;
    }

    for (uint32_t i = 0; i < out_rows; ++i) {
        const uint32_t top_y = top_y_start + i;
        const size_t bt_row = height_ - 1u - top_y;
        const size_t local_y = bt_row - y_row_origin;
        uint8_t* dst = rgb_out.data() + static_cast<size_t>(i) * width_ * 3u;
        const int16_t* yr = yp.data.data() + local_y * yp.stride;
        for (uint32_t col = 0; col < width_; ++col) {
            const uint8_t gray = clamp_u8(127 - normalize_coef(yr[col]));
            dst[col * 3u + 0u] = gray;
            dst[col * 3u + 1u] = gray;
            dst[col * 3u + 2u] = gray;
        }
    }
    return true;
}

} // namespace djvu
