// MIT License — C++17 translation of matyushkin/djvu-rs decode core
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace djvu {

using FourCC = std::array<uint8_t, 4>;

inline constexpr FourCC make_fourcc(const char (&s)[5]) {
    return {static_cast<uint8_t>(s[0]), static_cast<uint8_t>(s[1]),
            static_cast<uint8_t>(s[2]), static_cast<uint8_t>(s[3])};
}

inline uint16_t read_u16_be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t read_u24_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

inline uint32_t read_u32_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

// 1-bit-per-pixel packed bitmap (MSB-first within each byte, 1 = black, 0 = white).
struct Bitmap {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> data;

    static size_t compute_row_stride(uint32_t w) {
        return (static_cast<size_t>(w) + 7u) / 8u;
    }

    size_t row_stride() const { return compute_row_stride(width); }

    bool empty() const { return width == 0 || height == 0 || data.empty(); }

    static Bitmap create(uint32_t w, uint32_t h) {
        Bitmap bm;
        bm.width = w;
        bm.height = h;
        bm.data.assign(compute_row_stride(w) * static_cast<size_t>(h), 0u);
        return bm;
    }

    bool get(uint32_t x, uint32_t y) const {
        const size_t stride = row_stride();
        const size_t byte_idx = static_cast<size_t>(y) * stride + (x >> 3);
        const uint32_t bit_idx = 7u - (x & 7u);
        return ((data[byte_idx] >> bit_idx) & 1u) != 0;
    }

    void set(uint32_t x, uint32_t y, bool val) {
        const size_t stride = row_stride();
        const size_t byte_idx = static_cast<size_t>(y) * stride + (x >> 3);
        const uint32_t bit_idx = 7u - (x & 7u);
        if (val) {
            data[byte_idx] |= static_cast<uint8_t>(1u << bit_idx);
        } else {
            data[byte_idx] &= static_cast<uint8_t>(~(1u << bit_idx));
        }
    }

    void set_black(uint32_t x, uint32_t y) {
        const size_t stride = row_stride();
        const size_t byte_idx = static_cast<size_t>(y) * stride + (x >> 3);
        const uint32_t bit_idx = 7u - (x & 7u);
        data[byte_idx] |= static_cast<uint8_t>(1u << bit_idx);
    }
};

// 8-bit interleaved RGB image (3 bytes per pixel, top-to-bottom).
struct RgbImage {
    static constexpr size_t MAX_PIXELS = 64u * 1024u * 1024u;

    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgb;

    bool empty() const { return width == 0 || height == 0 || rgb.empty(); }

    bool allocate(uint32_t w, uint32_t h, uint8_t r = 255, uint8_t g = 255, uint8_t b = 255) {
        const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        if (w == 0 || h == 0 || px > MAX_PIXELS) return false;
        width = w;
        height = h;
        rgb.resize(static_cast<size_t>(px) * 3u);
        if (r == g && g == b) {
            std::memset(rgb.data(), r, rgb.size());
        } else {
            uint8_t* p = rgb.data();
            for (size_t i = 0; i < static_cast<size_t>(px); ++i, p += 3) {
                p[0] = r;
                p[1] = g;
                p[2] = b;
            }
        }
        return true;
    }

    void set_rgb(uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b) {
        if (x >= width || y >= height) return;
        const size_t idx = (static_cast<size_t>(y) * width + x) * 3u;
        rgb[idx + 0] = r;
        rgb[idx + 1] = g;
        rgb[idx + 2] = b;
    }

    RgbImage rotate_cw90() const {
        RgbImage dst;
        if (!dst.allocate(height, width, 255, 255, 255)) return {};
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const size_t s = (static_cast<size_t>(y) * width + x) * 3u;
                const uint32_t dx = height - 1u - y;
                const uint32_t dy = x;
                const size_t d = (static_cast<size_t>(dy) * height + dx) * 3u;
                dst.rgb[d + 0] = rgb[s + 0];
                dst.rgb[d + 1] = rgb[s + 1];
                dst.rgb[d + 2] = rgb[s + 2];
            }
        }
        return dst;
    }

    RgbImage rotate_180() const {
        RgbImage dst;
        if (!dst.allocate(width, height, 255, 255, 255)) return {};
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const size_t s = (static_cast<size_t>(y) * width + x) * 3u;
                const size_t d = (static_cast<size_t>(height - 1u - y) * width + (width - 1u - x)) * 3u;
                dst.rgb[d + 0] = rgb[s + 0];
                dst.rgb[d + 1] = rgb[s + 1];
                dst.rgb[d + 2] = rgb[s + 2];
            }
        }
        return dst;
    }

    RgbImage rotate_ccw90() const {
        RgbImage dst;
        if (!dst.allocate(height, width, 255, 255, 255)) return {};
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const size_t s = (static_cast<size_t>(y) * width + x) * 3u;
                const uint32_t dx = y;
                const uint32_t dy = width - 1u - x;
                const size_t d = (static_cast<size_t>(dy) * height + dx) * 3u;
                dst.rgb[d + 0] = rgb[s + 0];
                dst.rgb[d + 1] = rgb[s + 1];
                dst.rgb[d + 2] = rgb[s + 2];
            }
        }
        return dst;
    }
};

} // namespace djvu
