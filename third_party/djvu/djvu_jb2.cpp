// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-jb2)
#include "djvu_jb2.h"
#include "djvu_zp.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace djvu {
namespace {

constexpr size_t MAX_SYMBOL_PIXELS       = 16u * 1024u * 1024u;
constexpr size_t MAX_TOTAL_SYMBOL_PIXELS = 256u * 1024u * 1024u;
constexpr size_t MAX_PAGE_SYMBOL_WORK    = 64u * 1024u * 1024u;
constexpr size_t REFINE_PIXEL_WORK       = 4u;
constexpr size_t MAX_TOTAL_BLIT_PIXELS   = 256u * 1024u * 1024u;
constexpr size_t MAX_RECORDS             = 65536u;
constexpr size_t ZP_EOF_SLACK_BYTES      = 16u;

inline uint8_t sym_get(const Jb2Symbol& s, int32_t row, int32_t col) {
    if (row < 0 || row >= s.height || col < 0 || col >= s.width) return 0;
    const size_t stride = s.stride();
    const uint8_t b = s.data[static_cast<size_t>(row) * stride + static_cast<size_t>(col >> 3)];
    return static_cast<uint8_t>((b >> (7 - (col & 7))) & 1u);
}

inline void sym_set_black(Jb2Symbol& s, size_t row, size_t col) {
    const size_t stride = s.stride();
    s.data[row * stride + (col >> 3)] |= static_cast<uint8_t>(0x80u >> (col & 7u));
}

Jb2Symbol make_symbol_from_pool(int32_t w, int32_t h, std::vector<uint8_t>& pool) {
    const size_t bytes = (w > 0 && h > 0)
                             ? Jb2Symbol::row_stride_bytes(w) * static_cast<size_t>(h)
                             : 0u;
    if (pool.size() < bytes) pool.resize(bytes, 0u);
    if (bytes > 0u) std::memset(pool.data(), 0, bytes);
    Jb2Symbol sym;
    sym.width = w;
    sym.height = h;
    sym.data.swap(pool);
    sym.data.resize(bytes);
    return sym;
}

Jb2Symbol crop_symbol_and_recycle(Jb2Symbol&& sym, std::vector<uint8_t>& pool) {
    if (sym.width > 0 && sym.height > 0) {
        const size_t w = static_cast<size_t>(sym.width);
        const size_t h = static_cast<size_t>(sym.height);
        const size_t stride = sym.stride();
        const size_t last_col = w - 1u;
        const uint8_t* d = sym.data.data();

        bool top_has = false, bot_has = false, left_has = false, right_has = false;
        for (size_t i = 0; i < stride; ++i) {
            if (d[i] != 0) { top_has = true; break; }
        }
        for (size_t i = 0; i < stride; ++i) {
            if (d[(h - 1u) * stride + i] != 0) { bot_has = true; break; }
        }
        for (size_t r = 0; r < h; ++r) {
            if ((d[r * stride] & 0x80u) != 0) { left_has = true; break; }
        }
        const uint8_t right_mask = static_cast<uint8_t>(0x80u >> (last_col & 7u));
        const size_t right_byte = last_col >> 3;
        for (size_t r = 0; r < h; ++r) {
            if ((d[r * stride + right_byte] & right_mask) != 0) { right_has = true; break; }
        }
        if (top_has && bot_has && left_has && right_has) {
            pool.clear();
            pool.reserve(sym.data.size());
            return std::move(sym);
        }

        int32_t min_row = sym.height, max_row = -1;
        int32_t min_col = sym.width, max_col = -1;
        for (int32_t r = 0; r < sym.height; ++r) {
            const uint8_t* rb = d + static_cast<size_t>(r) * stride;
            int32_t bmin = -1, bmax = -1;
            for (size_t i = 0; i < stride; ++i) {
                if (rb[i] != 0) {
                    if (bmin < 0) bmin = static_cast<int32_t>(i);
                    bmax = static_cast<int32_t>(i);
                }
            }
            if (bmin >= 0) {
                int32_t clo = bmin * 8;
                uint8_t bv = rb[bmin];
                while ((bv & 0x80u) == 0u) { bv <<= 1; ++clo; }
                int32_t chi = bmax * 8 + 7;
                bv = rb[bmax];
                while ((bv & 0x01u) == 0u) { bv >>= 1; --chi; }
                if (chi >= sym.width) chi = sym.width - 1;
                min_row = std::min(min_row, r);
                max_row = std::max(max_row, r);
                min_col = std::min(min_col, clo);
                max_col = std::max(max_col, chi);
            }
        }
        Jb2Symbol out;
        if (max_row >= 0) {
            out.width = max_col - min_col + 1;
            out.height = max_row - min_row + 1;
            out.data.assign(out.stride() * static_cast<size_t>(out.height), 0u);
            for (int32_t r = min_row; r <= max_row; ++r) {
                for (int32_t c = min_col; c <= max_col; ++c) {
                    if (sym_get(sym, r, c)) {
                        sym_set_black(out, static_cast<size_t>(r - min_row),
                                      static_cast<size_t>(c - min_col));
                    }
                }
            }
        }
        pool = std::move(sym.data);
        return out;
    }
    pool = std::move(sym.data);
    return {};
}

// Binary-tree context arena for JB2 variable-length integers.
struct NumContext {
    std::vector<uint8_t> ctx = {0, 0};
    std::vector<uint32_t> left = {0, 0};
    std::vector<uint32_t> right = {0, 0};

    size_t get_left(size_t node) {
        if (left[node] == 0u) {
            const uint32_t idx = static_cast<uint32_t>(ctx.size());
            ctx.push_back(0);
            left.push_back(0);
            right.push_back(0);
            left[node] = idx;
        }
        return left[node];
    }

    size_t get_right(size_t node) {
        if (right[node] == 0u) {
            const uint32_t idx = static_cast<uint32_t>(ctx.size());
            ctx.push_back(0);
            left.push_back(0);
            right.push_back(0);
            right[node] = idx;
        }
        return right[node];
    }
};

int32_t decode_num(ZpDecoder& zp, NumContext& nc, int32_t low_in, int32_t high_in) {
    int64_t low = low_in;
    int64_t high = high_in;
    bool negative = false;
    int64_t cutoff = 0;
    uint32_t phase = 1;
    uint32_t range = 0xFFFFFFFFu;
    size_t node = 1u;

    while (range != 1u) {
        bool decision = false;
        if (low >= cutoff) {
            decision = true;
        } else if (high >= cutoff) {
            decision = zp.decode_bit(nc.ctx[node]);
        } else {
            decision = false;
        }

        node = decision ? nc.get_right(node) : nc.get_left(node);

        if (phase == 1u) {
            negative = !decision;
            if (negative) {
                const int64_t tmp = -low - 1;
                low = -high - 1;
                high = tmp;
            }
            phase = 2u;
            cutoff = 1;
        } else if (phase == 2u) {
            if (!decision) {
                phase = 3u;
                range = static_cast<uint32_t>((cutoff + 1) / 2);
                if (range == 1u) {
                    cutoff = 0;
                } else {
                    cutoff -= static_cast<int64_t>(range / 2u);
                }
            } else {
                cutoff = cutoff * 2 + 1;
            }
        } else {
            range /= 2u;
            if (range == 0u) range = 1u;
            if (range != 1u) {
                if (!decision) cutoff -= static_cast<int64_t>(range / 2u);
                else cutoff += static_cast<int64_t>(range / 2u);
            } else if (!decision) {
                cutoff -= 1;
            }
        }
    }
    return static_cast<int32_t>(negative ? (-cutoff - 1) : cutoff);
}

struct Baseline {
    int32_t arr[3] = {0, 0, 0};
    int32_t index = -1;

    void fill(int32_t v) { arr[0] = arr[1] = arr[2] = v; }
    void add(int32_t v) {
        ++index;
        if (index == 3) index = 0;
        arr[index] = v;
    }
    int32_t get_val() const {
        const int32_t a = arr[0], b = arr[1], c = arr[2];
        if ((a >= b && a <= c) || (a <= b && a >= c)) return a;
        if ((b >= a && b <= c) || (b <= a && b >= c)) return b;
        return c;
    }
};

struct CoordContexts {
    uint8_t offset_type = 0;
    NumContext hoff, voff, shoff, svoff;
};

struct LayoutState {
    int32_t first_left = -1;
    int32_t first_bottom = 0;
    int32_t last_right = 0;
    Baseline baseline;

    explicit LayoutState(int32_t image_height)
        : first_left(-1), first_bottom(image_height - 1), last_right(0) {}
};

std::pair<int32_t, int32_t> decode_symbol_coords(
    ZpDecoder& zp, CoordContexts& cc, LayoutState& layout,
    int32_t sym_w, int32_t sym_h) {
    const bool new_line = zp.decode_bit(cc.offset_type);
    int32_t x = 0, y = 0;
    if (new_line) {
        const int32_t hoff = decode_num(zp, cc.hoff, -262143, 262142);
        const int32_t voff = decode_num(zp, cc.voff, -262143, 262142);
        x = layout.first_left + hoff;
        y = layout.first_bottom + voff - sym_h + 1;
        layout.first_left = x;
        layout.first_bottom = y;
        layout.baseline.fill(y);
    } else {
        const int32_t hoff = decode_num(zp, cc.shoff, -262143, 262142);
        const int32_t voff = decode_num(zp, cc.svoff, -262143, 262142);
        x = layout.last_right + hoff;
        y = layout.baseline.get_val() + voff;
    }
    layout.baseline.add(y);
    layout.last_right = x + sym_w - 1;
    return {x, y};
}

struct WorkingDict {
    const Jb2Symbol* shared = nullptr;
    size_t shared_len = 0;
    std::vector<Jb2Symbol> local;

    WorkingDict(const Jb2Symbol* sh, size_t n) : shared(sh), shared_len(n) {}
    size_t size() const { return shared_len + local.size(); }
    bool empty() const { return size() == 0u; }
    void push(Jb2Symbol&& s) { local.push_back(std::move(s)); }
    const Jb2Symbol& operator[](size_t i) const {
        return (i < shared_len) ? shared[i] : local[i - shared_len];
    }
};

bool check_symbol_decode_budget(const ZpDecoder& zp, int32_t w, int32_t h,
                                size_t work, size_t& total, size_t max_total) {
    const uint64_t px = (w > 0 && h > 0) ? (static_cast<uint64_t>(w) * static_cast<uint64_t>(h)) : 0u;
    if (px > MAX_SYMBOL_PIXELS) return false;
    const uint64_t add = px * work;
    if (add > max_total || total > max_total - static_cast<size_t>(add)) return false;
    total += static_cast<size_t>(add);
    if (zp.synthetic_bytes() > ZP_EOF_SLACK_BYTES) return false;
    return true;
}

bool check_blit_budget(const Jb2Symbol& sym, size_t& total) {
    const uint64_t px = (sym.width > 0 && sym.height > 0)
                            ? (static_cast<uint64_t>(sym.width) * static_cast<uint64_t>(sym.height))
                            : 0u;
    if (px > MAX_TOTAL_BLIT_PIXELS || total > MAX_TOTAL_BLIT_PIXELS - static_cast<size_t>(px)) {
        return false;
    }
    total += static_cast<size_t>(px);
    return true;
}

inline void pack_row_into(const uint8_t* src, size_t width, uint8_t* dst) {
    const size_t full = width >> 3;
    const size_t rem = width & 7u;
    for (size_t i = 0; i < full; ++i) {
        const uint8_t* s = src + i * 8u;
        dst[i] = static_cast<uint8_t>(
            ((s[0] != 0) << 7) | ((s[1] != 0) << 6) | ((s[2] != 0) << 5) | ((s[3] != 0) << 4) |
            ((s[4] != 0) << 3) | ((s[5] != 0) << 2) | ((s[6] != 0) << 1) | (s[7] != 0));
    }
    if (rem > 0u) {
        const size_t base = full * 8u;
        uint8_t b = 0;
        for (size_t j = 0; j < rem; ++j) {
            if (src[base + j] != 0) b |= static_cast<uint8_t>(0x80u >> j);
        }
        dst[full] = b;
    }
}

inline void unpack_row_into(const uint8_t* src, size_t width, uint8_t* dst) {
    const size_t full = width >> 3;
    const size_t rem = width & 7u;
    for (size_t i = 0; i < full; ++i) {
        const uint8_t b = src[i];
        uint8_t* o = dst + i * 8u;
        o[0] = (b >> 7) & 1u;
        o[1] = (b >> 6) & 1u;
        o[2] = (b >> 5) & 1u;
        o[3] = (b >> 4) & 1u;
        o[4] = (b >> 3) & 1u;
        o[5] = (b >> 2) & 1u;
        o[6] = (b >> 1) & 1u;
        o[7] = b & 1u;
    }
    if (rem > 0u) {
        const uint8_t b = src[full];
        const size_t base = full * 8u;
        for (size_t j = 0; j < rem; ++j) {
            dst[base + j] = static_cast<uint8_t>((b >> (7u - j)) & 1u);
        }
    }
}

inline uint32_t pix_u(const uint8_t* row, size_t len, size_t col) {
    return (col < len) ? static_cast<uint32_t>(row[col]) : 0u;
}

inline uint32_t pix_i(const uint8_t* row, size_t len, int32_t col) {
    return (col >= 0 && static_cast<size_t>(col) < len) ? static_cast<uint32_t>(row[col]) : 0u;
}

bool decode_bitmap_direct(ZpDecoder& zp, uint8_t ctx[1024], int32_t width, int32_t height,
                          std::vector<uint8_t>& pool, Jb2Symbol& out) {
    if (width <= 0 || height <= 0) {
        out = make_symbol_from_pool(width, height, pool);
        return true;
    }
    const uint64_t px = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (px > MAX_SYMBOL_PIXELS) return false;

    out = make_symbol_from_pool(width, height, pool);
    const size_t w = static_cast<size_t>(width);
    const size_t h = static_cast<size_t>(height);
    const size_t stride = out.stride();

    std::vector<uint8_t> s_curr(w, 0u);
    std::vector<uint8_t> s_prev1(w, 0u);
    std::vector<uint8_t> s_prev2(w, 0u);

    for (size_t ri = h; ri-- > 0;) {
        std::fill(s_curr.begin(), s_curr.end(), 0u);
        const uint8_t* rp1 = s_prev1.data();
        const uint8_t* rp2 = s_prev2.data();
        uint32_t r2 = (pix_u(rp2, w, 0) << 1) | pix_u(rp2, w, 1);
        uint32_t r1 = (pix_u(rp1, w, 0) << 2) | (pix_u(rp1, w, 1) << 1) | pix_u(rp1, w, 2);
        uint32_t r0 = 0u;

        for (size_t col = 0; col < w; ++col) {
            const uint32_t idx = ((r2 << 7) | (r1 << 2) | r0) & 1023u;
            const uint32_t bit = zp.decode_bit(ctx[idx]) ? 1u : 0u;
            s_curr[col] = static_cast<uint8_t>(bit);
            r2 = ((r2 << 1) & 0x7u) | pix_u(rp2, w, col + 2u);
            r1 = ((r1 << 1) & 0x1Fu) | pix_u(rp1, w, col + 3u);
            r0 = ((r0 << 1) & 0x3u) | bit;
        }

        pack_row_into(s_curr.data(), w, out.data.data() + ri * stride);
        s_prev2.swap(s_prev1);
        s_prev1.swap(s_curr);
    }
    return true;
}

bool decode_bitmap_ref(ZpDecoder& zp, uint8_t ctx[2048], int32_t width, int32_t height,
                       const Jb2Symbol& mbm, std::vector<uint8_t>& pool, Jb2Symbol& out) {
    if (width <= 0 || height <= 0) {
        out = make_symbol_from_pool(width, height, pool);
        return true;
    }
    const uint64_t px = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (px > MAX_SYMBOL_PIXELS) return false;

    out = make_symbol_from_pool(width, height, pool);
    const int32_t crow = (height - 1) >> 1;
    const int32_t ccol = (width - 1) >> 1;
    const int32_t mrow = (mbm.height - 1) >> 1;
    const int32_t mcol = (mbm.width - 1) >> 1;
    const int32_t row_shift = mrow - crow;
    const int32_t col_shift = mcol - ccol;

    const size_t cw = static_cast<size_t>(width);
    const size_t cstride = out.stride();
    const size_t mw = (mbm.width > 0) ? static_cast<size_t>(mbm.width) : 0u;
    const size_t mstride = mbm.stride();

    std::vector<uint8_t> s_mbm_r2(mw, 0u);
    std::vector<uint8_t> s_mbm_r1(mw, 0u);
    std::vector<uint8_t> s_mbm_r0(mw, 0u);
    std::vector<uint8_t> s_cbm_curr(cw, 0u);
    std::vector<uint8_t> s_cbm_prev1(cw, 0u);

    auto unpack_mbm = [&](int32_t r, std::vector<uint8_t>& buf) -> bool {
        if (r < 0 || r >= mbm.height || mw == 0u) return false;
        unpack_row_into(mbm.data.data() + static_cast<size_t>(r) * mstride, mw, buf.data());
        return true;
    };

    const int32_t first_mr = (height - 1) + row_shift;
    bool have_r2 = unpack_mbm(first_mr + 1, s_mbm_r2);
    bool have_r1 = unpack_mbm(first_mr, s_mbm_r1);
    bool have_r0 = unpack_mbm(first_mr - 1, s_mbm_r0);

    for (int32_t row = height - 1; row >= 0; --row) {
        const int32_t mr = row + row_shift;
        const uint8_t* mbm_r2 = have_r2 ? s_mbm_r2.data() : nullptr;
        const size_t mbm_r2_len = have_r2 ? mw : 0u;
        const uint8_t* mbm_r1 = have_r1 ? s_mbm_r1.data() : nullptr;
        const size_t mbm_r1_len = have_r1 ? mw : 0u;
        const uint8_t* mbm_r0 = have_r0 ? s_mbm_r0.data() : nullptr;
        const size_t mbm_r0_len = have_r0 ? mw : 0u;

        const bool have_c1 = (row + 1 < height);
        const uint8_t* cbm_r1 = have_c1 ? s_cbm_prev1.data() : nullptr;
        const size_t cbm_r1_len = have_c1 ? cw : 0u;

        std::fill(s_cbm_curr.begin(), s_cbm_curr.end(), 0u);

        uint32_t c_r1 = (pix_i(cbm_r1, cbm_r1_len, 0) << 1) | pix_i(cbm_r1, cbm_r1_len, 1);
        uint32_t c_r0 = 0u;
        uint32_t m_r1 = (pix_i(mbm_r1, mbm_r1_len, col_shift - 1) << 2) |
                        (pix_i(mbm_r1, mbm_r1_len, col_shift) << 1) |
                        pix_i(mbm_r1, mbm_r1_len, col_shift + 1);
        uint32_t m_r0 = (pix_i(mbm_r0, mbm_r0_len, col_shift - 1) << 2) |
                        (pix_i(mbm_r0, mbm_r0_len, col_shift) << 1) |
                        pix_i(mbm_r0, mbm_r0_len, col_shift + 1);

        for (int32_t col = 0; col < width; ++col) {
            const uint32_t m_r2 = pix_i(mbm_r2, mbm_r2_len, col + col_shift);
            const uint32_t idx = ((c_r1 << 8) | (c_r0 << 7) | (m_r2 << 6) | (m_r1 << 3) | m_r0) & 2047u;
            const uint32_t bit = zp.decode_bit(ctx[idx]) ? 1u : 0u;
            if (bit) s_cbm_curr[static_cast<size_t>(col)] = 1u;

            c_r1 = ((c_r1 << 1) & 0x7u) | pix_i(cbm_r1, cbm_r1_len, col + 2);
            c_r0 = bit;
            m_r1 = ((m_r1 << 1) & 0x7u) | pix_i(mbm_r1, mbm_r1_len, col + col_shift + 2);
            m_r0 = ((m_r0 << 1) & 0x7u) | pix_i(mbm_r0, mbm_r0_len, col + col_shift + 2);
        }

        pack_row_into(s_cbm_curr.data(), cw, out.data.data() + static_cast<size_t>(row) * cstride);
        s_cbm_prev1.swap(s_cbm_curr);

        s_mbm_r2.swap(s_mbm_r1);
        have_r2 = have_r1;
        s_mbm_r1.swap(s_mbm_r0);
        have_r1 = have_r0;
        have_r0 = unpack_mbm(mr - 2, s_mbm_r0);
    }
    return true;
}

void blit_to_bitmap(Bitmap& bm, const Jb2Symbol& sym, int32_t x, int32_t y) {
    if (sym.width <= 0 || sym.height <= 0) return;
    const int32_t bw = static_cast<int32_t>(bm.width);
    const int32_t bh = static_cast<int32_t>(bm.height);
    const size_t bm_stride = bm.row_stride();
    const size_t sym_stride = sym.stride();

    if (x >= 0 && y >= 0 && x <= bw - sym.width && y <= bh - sym.height) {
        const size_t x_off = static_cast<size_t>(x);
        const size_t byte_off = x_off >> 3;
        const uint32_t bit_off = static_cast<uint32_t>(x_off & 7u);
        const size_t full = static_cast<size_t>(sym.width) >> 3;
        const size_t rem = static_cast<size_t>(sym.width) & 7u;
        const size_t bm_y_base = static_cast<size_t>(bh - 1 - y);

        if (bit_off == 0u) {
            for (size_t sr = 0; sr < static_cast<size_t>(sym.height); ++sr) {
                const uint8_t* src = sym.data.data() + sr * sym_stride;
                uint8_t* dst = bm.data.data() + (bm_y_base - sr) * bm_stride + byte_off;
                for (size_t i = 0; i < full; ++i) dst[i] |= src[i];
                if (rem > 0u) dst[full] |= src[full];
            }
        } else {
            const uint32_t lshift = 8u - bit_off;
            for (size_t sr = 0; sr < static_cast<size_t>(sym.height); ++sr) {
                const uint8_t* src = sym.data.data() + sr * sym_stride;
                const size_t row_off = (bm_y_base - sr) * bm_stride;
                for (size_t i = 0; i < full; ++i) {
                    const uint8_t s = src[i];
                    bm.data[row_off + byte_off + i] |= static_cast<uint8_t>(s >> bit_off);
                    bm.data[row_off + byte_off + i + 1u] |= static_cast<uint8_t>(s << lshift);
                }
                if (rem > 0u) {
                    const uint8_t s = src[full];
                    bm.data[row_off + byte_off + full] |= static_cast<uint8_t>(s >> bit_off);
                    const size_t ov = row_off + byte_off + full + 1u;
                    if (ov < bm.data.size()) {
                        bm.data[ov] |= static_cast<uint8_t>(s << lshift);
                    }
                }
            }
        }
        return;
    }

    for (int32_t sr = 0; sr < sym.height; ++sr) {
        const int32_t bm_y = bh - 1 - y - sr;
        if (bm_y < 0 || bm_y >= bh) continue;
        const size_t row_off = static_cast<size_t>(bm_y) * bm_stride;
        const size_t src_off = static_cast<size_t>(sr) * sym_stride;
        for (int32_t col = 0; col < sym.width; ++col) {
            const uint8_t b = sym.data[src_off + static_cast<size_t>(col >> 3)];
            if (((b >> (7 - (col & 7))) & 1u) != 0u) {
                const int32_t px = x + col;
                if (px >= 0 && px < bw) {
                    bm.data[row_off + static_cast<size_t>(px >> 3)] |= static_cast<uint8_t>(0x80u >> (px & 7));
                }
            }
        }
    }
}

void blit_to_bitmap_downsampled(Bitmap& bm, const Jb2Symbol& sym, int32_t x, int32_t y,
                                int32_t full_w, int32_t full_h, uint32_t shift) {
    if (sym.width <= 0 || sym.height <= 0) return;
    const int32_t dst_w = static_cast<int32_t>(bm.width);
    const int32_t dst_h = static_cast<int32_t>(bm.height);
    const size_t bm_stride = bm.row_stride();
    const size_t sym_stride = sym.stride();

    for (int32_t sr = 0; sr < sym.height; ++sr) {
        const int32_t full_y_top = full_h - 1 - (y + sr);
        if (full_y_top < 0 || full_y_top >= full_h) continue;
        const int32_t dy = full_y_top >> shift;
        if (dy >= dst_h) continue;
        const size_t row_off = static_cast<size_t>(dy) * bm_stride;
        const size_t src_off = static_cast<size_t>(sr) * sym_stride;
        for (int32_t col = 0; col < sym.width; ++col) {
            const uint8_t b = sym.data[src_off + static_cast<size_t>(col >> 3)];
            if (((b >> (7 - (col & 7))) & 1u) == 0u) continue;
            const int32_t full_x = x + col;
            if (full_x < 0 || full_x >= full_w) continue;
            const int32_t dx = full_x >> shift;
            if (dx >= dst_w) continue;
            bm.data[row_off + static_cast<size_t>(dx >> 3)] |= static_cast<uint8_t>(0x80u >> (dx & 7));
        }
    }
}

void blit_indexed_topdown(Bitmap& bm, std::vector<int32_t>& blit_map,
                          const Jb2Symbol& sym, int32_t x, int32_t y, int32_t blit_idx) {
    if (sym.width <= 0 || sym.height <= 0) return;
    const int32_t bw = static_cast<int32_t>(bm.width);
    const int32_t bh = static_cast<int32_t>(bm.height);
    const size_t bm_stride = bm.row_stride();
    const size_t sym_stride = sym.stride();

    for (int32_t sr = 0; sr < sym.height; ++sr) {
        const int32_t bm_y = bh - 1 - y - sr;
        if (bm_y < 0 || bm_y >= bh) continue;
        const size_t row_off = static_cast<size_t>(bm_y) * bm_stride;
        const size_t map_row = static_cast<size_t>(bm_y) * static_cast<size_t>(bw);
        const size_t src_off = static_cast<size_t>(sr) * sym_stride;
        for (int32_t col = 0; col < sym.width; ++col) {
            const uint8_t b = sym.data[src_off + static_cast<size_t>(col >> 3)];
            if (((b >> (7 - (col & 7))) & 1u) != 0u) {
                const int32_t px = x + col;
                if (px >= 0 && px < bw) {
                    bm.data[row_off + static_cast<size_t>(px >> 3)] |= static_cast<uint8_t>(0x80u >> (px & 7));
                    blit_map[map_row + static_cast<size_t>(px)] = blit_idx;
                }
            }
        }
    }
}

bool decode_image_impl(const uint8_t* data, size_t size, const Jb2Dict* shared_dict,
                       Bitmap& out_bitmap, std::vector<int32_t>* out_blit_map,
                       uint32_t shift, const std::atomic<bool>* cancelled) {
    ZpDecoder zp;
    if (!zp.init(data, size)) return false;

    NumContext record_type_ctx, image_size_ctx, symbol_width_ctx, symbol_height_ctx;
    NumContext inherit_dict_size_ctx, symbol_index_ctx, symbol_width_diff_ctx;
    NumContext symbol_height_diff_ctx, horiz_abs_loc_ctx, vert_abs_loc_ctx;
    NumContext comment_length_ctx, comment_octet_ctx;
    CoordContexts coord_ctx;

    uint8_t direct_ctx[1024]{};
    uint8_t refine_ctx[2048]{};
    size_t total_sym_work = 0;
    size_t total_blit_px = 0;
    std::vector<uint8_t> pool;

    int32_t rtype = decode_num(zp, record_type_ctx, 0, 11);
    size_t initial_dict_len = 0;
    if (rtype == 9) {
        initial_dict_len = static_cast<size_t>(std::max<int32_t>(0, decode_num(zp, inherit_dict_size_ctx, 0, 262142)));
        rtype = decode_num(zp, record_type_ctx, 0, 11);
    }
    (void)rtype;

    int32_t image_width = decode_num(zp, image_size_ctx, 0, 262142);
    if (image_width == 0) image_width = 200;
    int32_t image_height = decode_num(zp, image_size_ctx, 0, 262142);
    if (image_height == 0) image_height = 200;

    uint8_t flag_ctx = 0;
    if (zp.decode_bit(flag_ctx)) return false;

    const Jb2Symbol* init_ptr = nullptr;
    if (initial_dict_len > 0u) {
        if (!shared_dict || initial_dict_len > shared_dict->symbols.size()) return false;
        init_ptr = shared_dict->symbols.data();
    }
    WorkingDict dict(init_ptr, initial_dict_len);

    if (image_width <= 0 || image_height <= 0) return false;
    const uint64_t page_px = static_cast<uint64_t>(image_width) * static_cast<uint64_t>(image_height);
    if (page_px > RgbImage::MAX_PIXELS) return false;

    if (out_blit_map) shift = 0;
    if (shift > 16u) return false;
    const uint32_t page_w = (shift == 0u)
                                ? static_cast<uint32_t>(image_width)
                                : static_cast<uint32_t>((static_cast<uint64_t>(image_width) + (1ULL << shift) - 1ULL) >> shift);
    const uint32_t page_h = (shift == 0u)
                                ? static_cast<uint32_t>(image_height)
                                : static_cast<uint32_t>((static_cast<uint64_t>(image_height) + (1ULL << shift) - 1ULL) >> shift);

    out_bitmap = Bitmap::create(page_w, page_h);
    if (out_blit_map) {
        out_blit_map->assign(static_cast<size_t>(page_w) * static_cast<size_t>(page_h), -1);
    }

    LayoutState layout(image_height);
    int32_t blit_count = 0;
    size_t record_count = 0;

    auto do_blit = [&](const Jb2Symbol& sym, int32_t x, int32_t y) {
        if (out_blit_map) {
            blit_indexed_topdown(out_bitmap, *out_blit_map, sym, x, y, blit_count);
            ++blit_count;
        } else if (shift == 0u) {
            blit_to_bitmap(out_bitmap, sym, x, y);
        } else {
            blit_to_bitmap_downsampled(out_bitmap, sym, x, y, image_width, image_height, shift);
        }
    };

    while (true) {
        if ((record_count & 255u) == 0u && cancelled && cancelled->load(std::memory_order_relaxed)) {
            return false;
        }
        if (zp.synthetic_bytes() > ZP_EOF_SLACK_BYTES) return false;
        if (record_count >= MAX_RECORDS) return false;
        ++record_count;

        const int32_t rec = decode_num(zp, record_type_ctx, 0, 11);
        switch (rec) {
            case 1:
            case 2:
            case 3: {
                const int32_t w = decode_num(zp, symbol_width_ctx, 0, 262142);
                const int32_t h = decode_num(zp, symbol_height_ctx, 0, 262142);
                if (!check_symbol_decode_budget(zp, w, h, 1u, total_sym_work, MAX_PAGE_SYMBOL_WORK)) {
                    return false;
                }
                Jb2Symbol bm;
                if (!decode_bitmap_direct(zp, direct_ctx, w, h, pool, bm)) return false;
                if (rec == 1 || rec == 3) {
                    const auto [x, y] = decode_symbol_coords(zp, coord_ctx, layout, bm.width, bm.height);
                    if (!check_blit_budget(bm, total_blit_px)) return false;
                    do_blit(bm, x, y);
                }
                if (rec == 1 || rec == 2) {
                    dict.push(crop_symbol_and_recycle(std::move(bm), pool));
                } else {
                    pool = std::move(bm.data);
                }
                break;
            }
            case 4:
            case 5:
            case 6: {
                if (dict.empty()) return false;
                const int32_t idx_i = decode_num(zp, symbol_index_ctx, 0, static_cast<int32_t>(dict.size()) - 1);
                if (idx_i < 0 || static_cast<size_t>(idx_i) >= dict.size()) return false;
                const size_t idx = static_cast<size_t>(idx_i);
                const int32_t wdiff = decode_num(zp, symbol_width_diff_ctx, -262143, 262142);
                const int32_t hdiff = decode_num(zp, symbol_height_diff_ctx, -262143, 262142);
                const int32_t cw = dict[idx].width + wdiff;
                const int32_t ch = dict[idx].height + hdiff;
                if (!check_symbol_decode_budget(zp, cw, ch, REFINE_PIXEL_WORK, total_sym_work, MAX_PAGE_SYMBOL_WORK)) {
                    return false;
                }
                Jb2Symbol cbm;
                if (!decode_bitmap_ref(zp, refine_ctx, cw, ch, dict[idx], pool, cbm)) return false;
                if (rec == 4 || rec == 6) {
                    const auto [x, y] = decode_symbol_coords(zp, coord_ctx, layout, cbm.width, cbm.height);
                    if (!check_blit_budget(cbm, total_blit_px)) return false;
                    do_blit(cbm, x, y);
                }
                if (rec == 4 || rec == 5) {
                    dict.push(crop_symbol_and_recycle(std::move(cbm), pool));
                } else {
                    pool = std::move(cbm.data);
                }
                break;
            }
            case 7: {
                if (dict.empty()) return false;
                const int32_t idx_i = decode_num(zp, symbol_index_ctx, 0, static_cast<int32_t>(dict.size()) - 1);
                if (idx_i < 0 || static_cast<size_t>(idx_i) >= dict.size()) return false;
                const Jb2Symbol& sym = dict[static_cast<size_t>(idx_i)];
                const auto [x, y] = decode_symbol_coords(zp, coord_ctx, layout, sym.width, sym.height);
                if (!check_blit_budget(sym, total_blit_px)) return false;
                do_blit(sym, x, y);
                break;
            }
            case 8: {
                const int32_t w = decode_num(zp, symbol_width_ctx, 0, 262142);
                const int32_t h = decode_num(zp, symbol_height_ctx, 0, 262142);
                if (!check_symbol_decode_budget(zp, w, h, 1u, total_sym_work, MAX_PAGE_SYMBOL_WORK)) {
                    return false;
                }
                Jb2Symbol bm;
                if (!decode_bitmap_direct(zp, direct_ctx, w, h, pool, bm)) return false;
                const int32_t left = decode_num(zp, horiz_abs_loc_ctx, 1, image_width);
                const int32_t top = decode_num(zp, vert_abs_loc_ctx, 1, image_height);
                const int32_t x = left - 1;
                const int32_t y = top - h;
                if (!check_blit_budget(bm, total_blit_px)) return false;
                do_blit(bm, x, y);
                pool = std::move(bm.data);
                break;
            }
            case 9:
                break;
            case 10: {
                const int32_t length = decode_num(zp, comment_length_ctx, 0, 262142);
                for (int32_t i = 0; i < length; ++i) {
                    (void)decode_num(zp, comment_octet_ctx, 0, 255);
                }
                break;
            }
            case 11:
                return true;
            default:
                return false;
        }
    }
}

} // namespace

bool decode_jb2_dict(const uint8_t* data, size_t size, const Jb2Dict* inherited,
                     Jb2Dict& out, const std::atomic<bool>* cancelled) {
    out.symbols.clear();
    ZpDecoder zp;
    if (!zp.init(data, size)) return false;

    NumContext record_type_ctx, image_size_ctx, symbol_width_ctx, symbol_height_ctx;
    NumContext inherit_dict_size_ctx, symbol_index_ctx, symbol_width_diff_ctx;
    NumContext symbol_height_diff_ctx, comment_length_ctx, comment_octet_ctx;

    uint8_t direct_ctx[1024]{};
    uint8_t refine_ctx[2048]{};
    size_t total_sym_work = 0;
    std::vector<uint8_t> pool;

    int32_t rtype = decode_num(zp, record_type_ctx, 0, 11);
    size_t initial_dict_len = 0;
    if (rtype == 9) {
        initial_dict_len = static_cast<size_t>(std::max<int32_t>(0, decode_num(zp, inherit_dict_size_ctx, 0, 262142)));
        rtype = decode_num(zp, record_type_ctx, 0, 11);
    }
    (void)rtype;
    (void)decode_num(zp, image_size_ctx, 0, 262142);
    (void)decode_num(zp, image_size_ctx, 0, 262142);

    uint8_t flag_ctx = 0;
    if (zp.decode_bit(flag_ctx)) return false;

    const Jb2Symbol* init_ptr = nullptr;
    if (initial_dict_len > 0u) {
        if (!inherited || initial_dict_len > inherited->symbols.size()) return false;
        init_ptr = inherited->symbols.data();
    }
    WorkingDict dict(init_ptr, initial_dict_len);

    size_t record_count = 0;
    while (true) {
        if ((record_count & 255u) == 0u && cancelled && cancelled->load(std::memory_order_relaxed)) {
            return false;
        }
        if (zp.synthetic_bytes() > ZP_EOF_SLACK_BYTES) return false;
        if (record_count >= MAX_RECORDS) return false;
        ++record_count;

        const int32_t rec = decode_num(zp, record_type_ctx, 0, 11);
        switch (rec) {
            case 2: {
                const int32_t w = decode_num(zp, symbol_width_ctx, 0, 262142);
                const int32_t h = decode_num(zp, symbol_height_ctx, 0, 262142);
                if (!check_symbol_decode_budget(zp, w, h, 1u, total_sym_work, MAX_TOTAL_SYMBOL_PIXELS)) {
                    return false;
                }
                Jb2Symbol bm;
                if (!decode_bitmap_direct(zp, direct_ctx, w, h, pool, bm)) return false;
                dict.push(crop_symbol_and_recycle(std::move(bm), pool));
                break;
            }
            case 5: {
                if (dict.empty()) return false;
                const int32_t idx_i = decode_num(zp, symbol_index_ctx, 0, static_cast<int32_t>(dict.size()) - 1);
                if (idx_i < 0 || static_cast<size_t>(idx_i) >= dict.size()) return false;
                const size_t idx = static_cast<size_t>(idx_i);
                const int32_t wdiff = decode_num(zp, symbol_width_diff_ctx, -262143, 262142);
                const int32_t hdiff = decode_num(zp, symbol_height_diff_ctx, -262143, 262142);
                const int32_t cw = dict[idx].width + wdiff;
                const int32_t ch = dict[idx].height + hdiff;
                if (!check_symbol_decode_budget(zp, cw, ch, 1u, total_sym_work, MAX_TOTAL_SYMBOL_PIXELS)) {
                    return false;
                }
                Jb2Symbol cbm;
                if (!decode_bitmap_ref(zp, refine_ctx, cw, ch, dict[idx], pool, cbm)) return false;
                dict.push(crop_symbol_and_recycle(std::move(cbm), pool));
                break;
            }
            case 9:
                break;
            case 10: {
                const int32_t length = decode_num(zp, comment_length_ctx, 0, 262142);
                for (int32_t i = 0; i < length; ++i) {
                    (void)decode_num(zp, comment_octet_ctx, 0, 255);
                }
                break;
            }
            case 11:
                out.symbols.reserve(dict.size());
                for (size_t i = 0; i < dict.shared_len; ++i) out.symbols.push_back(dict.shared[i]);
                for (auto& s : dict.local) out.symbols.push_back(std::move(s));
                return true;
            default:
                return false;
        }
    }
}

bool decode_jb2_image(const uint8_t* data, size_t size, const Jb2Dict* shared_dict,
                      Bitmap& out_bitmap, uint32_t shift,
                      const std::atomic<bool>* cancelled) {
    return decode_image_impl(data, size, shared_dict, out_bitmap, nullptr, shift, cancelled);
}

bool decode_jb2_image_indexed(const uint8_t* data, size_t size, const Jb2Dict* shared_dict,
                              Bitmap& out_bitmap, std::vector<int32_t>& out_blit_map,
                              const std::atomic<bool>* cancelled) {
    return decode_image_impl(data, size, shared_dict, out_bitmap, &out_blit_map, 0u, cancelled);
}

} // namespace djvu
