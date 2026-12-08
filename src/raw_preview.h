/*
 * raw_preview.h - Zero-dependency Camera RAW embedded JPEG preview extractor
 *
 * Copyright (c) 2025 Clifford Yapp
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct RawPreviewSlice {
    uint64_t offset = 0;
    uint64_t length = 0;
    int orientation = 1; // EXIF orientation 1..8 (1 = normal)
    explicit operator bool() const { return length >= 128; }
};

// Returns true if lower-cased extension (without leading dot) is a supported Camera RAW format.
bool is_camera_raw_ext_lower(std::string_view lower_ext);

// Inspect a Camera RAW file on disk using bounded reads to locate its largest embedded JPEG preview.
bool locate_raw_jpeg_preview_file(const std::string& path, RawPreviewSlice& out);

// Inspect an in-memory Camera RAW buffer to locate its largest embedded JPEG preview.
bool locate_raw_jpeg_preview_memory(const uint8_t* data, size_t size, RawPreviewSlice& out);

// Convenience: extract the embedded JPEG preview bytes from a Camera RAW file on disk.
bool extract_raw_jpeg_preview_file(const std::string& path, std::vector<uint8_t>& jpeg_out, int& orientation_out);
