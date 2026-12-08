/*
 * color_management.h - Optional ICC color profile conversion to sRGB via lcms2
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
#include <vector>

// Converts an interleaved 8-bit RGB24 pixel buffer in-place from an embedded ICC
// RGB profile to standard sRGB using Little CMS 2 (if compiled with PICEXPLORE_HAVE_LCMS2).
// Returns true if a transform was applied, false if lcms2 is disabled, the profile
// is invalid/non-RGB/empty, or no transform was needed.
bool apply_icc_profile_to_srgb(const uint8_t* icc_data, size_t icc_size,
                               uint8_t* rgb_pixels, size_t pixel_count);

// Converts an interleaved 8-bit CMYK pixel buffer to RGB24 sRGB using an embedded
// CMYK ICC profile (if compiled with PICEXPLORE_HAVE_LCMS2).
// Set adobe_inverted = true for Adobe APP14 / JPEG YCCK/CMYK inverted ink values
// (0 = 100% ink, 255 = 0% ink). Returns false if no valid CMYK ICC transform applies.
bool apply_cmyk_icc_profile_to_srgb(const uint8_t* icc_data, size_t icc_size,
                                    const uint8_t* cmyk_pixels, uint8_t* rgb_out,
                                    size_t pixel_count, bool adobe_inverted = true);
