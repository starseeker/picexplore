// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-zp)
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace djvu {

// ZP coder state tables from the DjVu v3 specification (251 valid + 5 padding entries).
extern const uint16_t ZP_PROB[256];
extern const uint16_t ZP_THRESHOLD[256];
extern const uint8_t  ZP_MPS_NEXT[256];
extern const uint8_t  ZP_LPS_NEXT[256];

inline uint32_t leading_ones_u16(uint32_t v) {
    const uint32_t inv = (~v) & 0xFFFFu;
    if (inv == 0u) return 16u;
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<uint32_t>(__builtin_clz(inv) - 16);
#else
    uint32_t n = 0;
    for (uint32_t bit = 0x8000u; bit != 0u && (v & bit) != 0u; bit >>= 1) ++n;
    return n;
#endif
}

// ZP (Z-Prime) adaptive binary arithmetic decoder.
struct ZpDecoder {
    uint32_t a = 0;
    uint32_t c = 0;
    uint32_t fence = 0;
    uint32_t bit_buf = 0;
    int32_t bit_count = 0;
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;

    bool init(const uint8_t* bytes, size_t size) {
        if (!bytes || size < 2) return false;
        a = 0;
        c = 0;
        fence = 0;
        bit_buf = 0;
        bit_count = 0;
        data = bytes;
        len = size;
        pos = 0;

        const uint32_t high = read_byte();
        const uint32_t low = read_byte();
        c = (high << 8) | low;
        refill_buffer();
        fence = std::min<uint32_t>(c, 0x7FFFu);
        return true;
    }

    inline uint8_t read_byte() {
        const uint8_t b = (pos < len) ? data[pos] : 0xFFu;
        ++pos;
        return b;
    }

    inline void refill_buffer() {
        while (bit_count <= 24) {
            bit_buf = (bit_buf << 8) | static_cast<uint32_t>(read_byte());
            bit_count += 8;
        }
    }

    inline bool is_exhausted() const { return pos >= len; }

    inline size_t synthetic_bytes() const {
        return (pos > len) ? (pos - len) : 0u;
    }

    inline void renormalize() {
        const uint32_t shift = leading_ones_u16(a);
        bit_count -= static_cast<int32_t>(shift);
        a = (a << shift) & 0xFFFFu;
        if (shift > 0u) {
            const uint32_t mask = (1u << shift) - 1u;
            const uint32_t bits = (bit_count >= 0 && bit_count < 32)
                                      ? ((bit_buf >> static_cast<uint32_t>(bit_count)) & mask)
                                      : 0u;
            c = ((c << shift) | bits) & 0xFFFFu;
        }
        if (bit_count < 16) {
            refill_buffer();
        }
        fence = std::min<uint32_t>(c, 0x7FFFu);
    }

    inline bool decode_bit(uint8_t& ctx) {
        const size_t state = ctx;
        const uint32_t mps_bit = static_cast<uint32_t>(state & 1u);
        const uint32_t z = a + static_cast<uint32_t>(ZP_PROB[state]);

        if (z <= fence) {
            a = z;
            return mps_bit != 0u;
        }

        const uint32_t boundary = 0x6000u + ((a + z) >> 2);
        const uint32_t z_clamped = std::min(z, boundary);

        if (z_clamped > c) {
            const uint32_t lps_bit = 1u - mps_bit;
            const uint32_t complement = 0x10000u - z_clamped;
            a = (a + complement) & 0xFFFFu;
            c = (c + complement) & 0xFFFFu;
            ctx = ZP_LPS_NEXT[state];
            renormalize();
            return lps_bit != 0u;
        } else {
            if (a >= static_cast<uint32_t>(ZP_THRESHOLD[state])) {
                ctx = ZP_MPS_NEXT[state];
            }
            bit_count -= 1;
            a = (z_clamped << 1) & 0xFFFFu;
            const uint32_t bit = (bit_count >= 0 && bit_count < 32)
                                     ? ((bit_buf >> static_cast<uint32_t>(bit_count)) & 1u)
                                     : 0u;
            c = ((c << 1) | bit) & 0xFFFFu;
            if (bit_count < 16) {
                refill_buffer();
            }
            fence = std::min<uint32_t>(c, 0x7FFFu);
            return mps_bit != 0u;
        }
    }

    inline bool passthrough_with_threshold(uint16_t z16) {
        const uint32_t z = z16;
        if (z > c) {
            const uint32_t complement = 0x10000u - z;
            a = (a + complement) & 0xFFFFu;
            c = (c + complement) & 0xFFFFu;
            renormalize();
            return true;
        } else {
            bit_count -= 1;
            a = (z << 1) & 0xFFFFu;
            const uint32_t bit = (bit_count >= 0 && bit_count < 32)
                                     ? ((bit_buf >> static_cast<uint32_t>(bit_count)) & 1u)
                                     : 0u;
            c = ((c << 1) | bit) & 0xFFFFu;
            if (bit_count < 16) {
                refill_buffer();
            }
            fence = std::min<uint32_t>(c, 0x7FFFu);
            return false;
        }
    }

    // Passthrough mode for BZZ / JB2 (z = 0x8000 + (a >> 1)).
    inline bool decode_passthrough() {
        return passthrough_with_threshold(static_cast<uint16_t>(0x8000u + (a >> 1)));
    }

    // Passthrough mode for IW44 (z = 0x8000 + (3 * a / 8)).
    inline bool decode_passthrough_iw44() {
        return passthrough_with_threshold(static_cast<uint16_t>(0x8000u + (3u * a) / 8u));
    }
};

} // namespace djvu
