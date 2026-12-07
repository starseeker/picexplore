// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-bzz)
#include "djvu_bzz.h"
#include "djvu_zp.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

namespace djvu {
namespace {

constexpr size_t CTX_COUNT = 300;
constexpr size_t FREQ_SLOTS = 4;
constexpr size_t LEVEL_CTXIDS = 3;
constexpr size_t MAX_BLOCK_SIZE = 4u * 1024u * 1024u;
constexpr size_t MAX_OUTPUT_SIZE = 256u * 1024u * 1024u;
constexpr size_t ZP_EOF_SLACK_BYTES = 16;
constexpr size_t SPIN_CHECK_INTERVAL = 4096;

uint32_t decode_raw_bits(ZpDecoder& zp, uint32_t bit_count) {
    const uint32_t limit = 1u << bit_count;
    uint32_t n = 1u;
    while (n < limit) {
        n = (n << 1) | (zp.decode_passthrough() ? 1u : 0u);
    }
    return n - limit;
}

inline uint32_t decode_ctx_bits(ZpDecoder& zp, uint8_t* ctx, size_t base, uint32_t n_bits) {
    const size_t subtree_offset = base - 1u;
    const uint32_t limit = 1u << n_bits;
    uint32_t nn = 1u;
    while (nn < limit) {
        nn = (nn << 1) | (zp.decode_bit(ctx[subtree_offset + nn]) ? 1u : 0u);
    }
    return nn - limit;
}

bool decode_mtf_phase(ZpDecoder& zp, uint8_t* ctx, size_t block_size,
                      std::vector<uint8_t>& bwt_data, size_t& marker_pos_out) {
    uint32_t freq_shift = 0;
    if (zp.decode_passthrough()) {
        ++freq_shift;
        if (zp.decode_passthrough()) {
            ++freq_shift;
        }
    }

    uint8_t mtf_order[256];
    for (int i = 0; i < 256; ++i) mtf_order[i] = static_cast<uint8_t>(i);
    uint32_t freq_counts[FREQ_SLOTS] = {0, 0, 0, 0};
    uint32_t freq_add = 4;
    uint32_t last_mtf_pos = 3;
    bool has_marker = false;
    size_t marker_pos = 0;

    bwt_data.resize(block_size);

    for (size_t sym_idx = 0; sym_idx < block_size; ++sym_idx) {
        if ((sym_idx % SPIN_CHECK_INTERVAL) == 0 && zp.synthetic_bytes() > ZP_EOF_SLACK_BYTES) {
            return false;
        }

        const size_t ctx_id = std::min<uint32_t>(last_mtf_pos, static_cast<uint32_t>(LEVEL_CTXIDS - 1u));
        uint32_t mtf_position = 0;
        size_t ctx_offset = 0;

        if (zp.decode_bit(ctx[ctx_offset + ctx_id])) {
            mtf_position = 0;
        } else {
            ctx_offset += LEVEL_CTXIDS;
            if (zp.decode_bit(ctx[ctx_offset + ctx_id])) {
                mtf_position = 1;
            } else {
                ctx_offset += LEVEL_CTXIDS;
                if (zp.decode_bit(ctx[ctx_offset])) {
                    mtf_position = 2u + decode_ctx_bits(zp, ctx, ctx_offset + 1u, 1u);
                } else {
                    ctx_offset += 2u;
                    if (zp.decode_bit(ctx[ctx_offset])) {
                        mtf_position = 4u + decode_ctx_bits(zp, ctx, ctx_offset + 1u, 2u);
                    } else {
                        ctx_offset += 4u;
                        if (zp.decode_bit(ctx[ctx_offset])) {
                            mtf_position = 8u + decode_ctx_bits(zp, ctx, ctx_offset + 1u, 3u);
                        } else {
                            ctx_offset += 8u;
                            if (zp.decode_bit(ctx[ctx_offset])) {
                                mtf_position = 16u + decode_ctx_bits(zp, ctx, ctx_offset + 1u, 4u);
                            } else {
                                ctx_offset += 16u;
                                if (zp.decode_bit(ctx[ctx_offset])) {
                                    mtf_position = 32u + decode_ctx_bits(zp, ctx, ctx_offset + 1u, 5u);
                                } else {
                                    ctx_offset += 32u;
                                    if (zp.decode_bit(ctx[ctx_offset])) {
                                        mtf_position = 64u + decode_ctx_bits(zp, ctx, ctx_offset + 1u, 6u);
                                    } else {
                                        ctx_offset += 64u;
                                        if (zp.decode_bit(ctx[ctx_offset])) {
                                            mtf_position = 128u + decode_ctx_bits(zp, ctx, ctx_offset + 1u, 7u);
                                        } else {
                                            mtf_position = 256u;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        last_mtf_pos = mtf_position;

        if (mtf_position == 256u) {
            bwt_data[sym_idx] = 0;
            marker_pos = sym_idx;
            has_marker = true;
        } else {
            const uint8_t sym = mtf_order[mtf_position];
            bwt_data[sym_idx] = sym;

            freq_add = freq_add + (freq_add >> freq_shift);
            if (freq_add > 0x10000000u) {
                freq_add >>= 24;
                for (size_t k = 0; k < FREQ_SLOTS; ++k) freq_counts[k] >>= 24;
            }

            uint32_t combined_freq = freq_add;
            if (mtf_position < FREQ_SLOTS) {
                const uint32_t cur = freq_counts[mtf_position];
                combined_freq = (std::numeric_limits<uint32_t>::max() - combined_freq < cur)
                                    ? std::numeric_limits<uint32_t>::max()
                                    : (combined_freq + cur);
            }

            size_t insert_at = mtf_position;
            if (insert_at >= FREQ_SLOTS) {
                const size_t count = insert_at - (FREQ_SLOTS - 1u);
                std::memmove(mtf_order + FREQ_SLOTS, mtf_order + (FREQ_SLOTS - 1u), count);
                insert_at = FREQ_SLOTS - 1u;
            }
            while (insert_at > 0) {
                const uint32_t prev_freq = freq_counts[insert_at - 1u];
                if (combined_freq >= prev_freq) {
                    mtf_order[insert_at] = mtf_order[insert_at - 1u];
                    freq_counts[insert_at] = prev_freq;
                    --insert_at;
                } else {
                    break;
                }
            }
            mtf_order[insert_at] = sym;
            freq_counts[insert_at] = combined_freq;
        }
    }

    if (!has_marker) return false;
    marker_pos_out = marker_pos;
    return true;
}

bool inverse_bwt(const std::vector<uint8_t>& bwt_data, size_t marker_pos,
                 std::vector<uint8_t>& out_append) {
    const size_t total = bwt_data.size();
    if (total == 0) return true;
    if (marker_pos >= total) return false;

    uint32_t byte_count[256] = {};
    std::vector<uint32_t> rank(total, 0u);

    for (size_t i = 0; i < total; ++i) {
        if (i == marker_pos) continue;
        const size_t bv = bwt_data[i];
        rank[i] = (static_cast<uint32_t>(bv) << 24) | (byte_count[bv] & 0x00FFFFFFu);
        ++byte_count[bv];
    }

    uint32_t sorted_start[256] = {};
    uint32_t running = 1u; // position 0 reserved for marker
    for (size_t bv = 0; bv < 256; ++bv) {
        sorted_start[bv] = running;
        running += byte_count[bv];
    }

    const size_t output_len = total - 1u;
    const size_t base = out_append.size();
    out_append.resize(base + output_len);

    size_t follow = 0;
    size_t remaining = output_len;
    while (remaining > 0) {
        if (follow >= total) return false;
        const uint32_t encoded = rank[follow];
        const uint8_t byte_val = static_cast<uint8_t>(encoded >> 24);
        const uint32_t occurrence = encoded & 0x00FFFFFFu;
        --remaining;
        out_append[base + remaining] = byte_val;
        follow = static_cast<size_t>(sorted_start[byte_val] + occurrence);
    }
    return true;
}

} // namespace

bool bzz_decode(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    out.clear();
    ZpDecoder zp;
    if (!zp.init(data, size)) return false;

    std::array<uint8_t, CTX_COUNT> ctx{};
    std::vector<uint8_t> bwt_data;

    while (true) {
        const uint32_t block_size = decode_raw_bits(zp, 24u);
        if (block_size == 0u) break;
        if (block_size > MAX_BLOCK_SIZE) {
            out.clear();
            return false;
        }
        if (out.size() + (block_size > 0 ? block_size - 1u : 0u) > MAX_OUTPUT_SIZE) {
            out.clear();
            return false;
        }
        size_t marker_pos = 0;
        if (!decode_mtf_phase(zp, ctx.data(), block_size, bwt_data, marker_pos)) {
            out.clear();
            return false;
        }
        if (!inverse_bwt(bwt_data, marker_pos, out)) {
            out.clear();
            return false;
        }
    }
    return true;
}

} // namespace djvu
