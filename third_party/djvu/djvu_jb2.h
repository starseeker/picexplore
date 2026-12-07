// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-jb2)
#pragma once

#include "djvu_types.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace djvu {

struct Jb2Symbol {
    int32_t width = 0;
    int32_t height = 0;
    std::vector<uint8_t> data; // 1 bpp MSB-first packed, row 0 = bottom

    static size_t row_stride_bytes(int32_t w) {
        return (w > 0) ? (static_cast<size_t>(w) + 7u) / 8u : 0u;
    }
    size_t stride() const { return row_stride_bytes(width); }
};

struct Jb2Dict {
    std::vector<Jb2Symbol> symbols;
};

// Decode a JB2 dictionary stream (Djbz chunk).
bool decode_jb2_dict(const uint8_t* data, size_t size,
                     const Jb2Dict* inherited,
                     Jb2Dict& out,
                     const std::atomic<bool>* cancelled = nullptr);

// Decode a JB2 image stream (Sjbz chunk) into a top-down 1-bpp Bitmap.
// If shift > 0, OR-reduces pixels directly into a ceil(w/2^shift) x ceil(h/2^shift) Bitmap.
bool decode_jb2_image(const uint8_t* data, size_t size,
                      const Jb2Dict* shared_dict,
                      Bitmap& out_bitmap,
                      uint32_t shift = 0,
                      const std::atomic<bool>* cancelled = nullptr);

// Decode a JB2 image stream with per-pixel blit record index map (for FGbz color palette).
// out_blit_map has length out_bitmap.width * out_bitmap.height, top-to-bottom (-1 = background).
bool decode_jb2_image_indexed(const uint8_t* data, size_t size,
                              const Jb2Dict* shared_dict,
                              Bitmap& out_bitmap,
                              std::vector<int32_t>& out_blit_map,
                              const std::atomic<bool>* cancelled = nullptr);

} // namespace djvu
