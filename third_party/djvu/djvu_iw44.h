// MIT License — C++17 translation of matyushkin/djvu-rs (djvu-iw44)
#pragma once

#include "djvu_types.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace djvu {

// Progressive IW44 wavelet decoder (supports PM44/BM44/BG44/FG44/TH44 chunks).
class Iw44Image {
public:
    Iw44Image();
    ~Iw44Image();
    Iw44Image(Iw44Image&&) noexcept;
    Iw44Image& operator=(Iw44Image&&) noexcept;

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    bool is_color() const { return is_color_; }
    bool empty() const { return width_ == 0 || height_ == 0; }

    // Feed chunks in document order (serial 0, 1, 2, ...).
    bool decode_chunk(const uint8_t* data, size_t size,
                      const std::atomic<bool>* cancelled = nullptr);

    // Reconstruct into RGB24 image at resolution ceil(w/subsample) x ceil(h/subsample).
    // Supports power-of-two fast compact path for subsample = 1, 2, 4, 8 and any subsample >= 1.
    bool to_rgb(RgbImage& out, uint32_t subsample = 1,
                const std::atomic<bool>* cancelled = nullptr) const;

    // Reconstruct a top-down horizontal band [top_y_start, top_y_end) at full resolution (subsample = 1)
    // using bounded-memory windowed inverse wavelet transform (8-block halo = bit-exact vs full decode).
    // Writes (top_y_end - top_y_start) * width_ * 3 bytes to rgb_out.
    bool to_rgb_band(uint32_t top_y_start, uint32_t top_y_end,
                     std::vector<uint8_t>& rgb_out,
                     const std::atomic<bool>* cancelled = nullptr) const;

private:
    struct PlaneDecoder;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool is_color_ = false;
    uint8_t delay_ = 0;
    bool chroma_half_ = false;
    size_t cslice_ = 0;
    uint32_t next_serial_ = 0;

    std::unique_ptr<PlaneDecoder> y_;
    std::unique_ptr<PlaneDecoder> cb_;
    std::unique_ptr<PlaneDecoder> cr_;
};

} // namespace djvu
