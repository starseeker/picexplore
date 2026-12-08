/*
 * color_management.cpp - Optional ICC color profile conversion to sRGB via lcms2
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

#include "color_management.h"

#ifdef PICEXPLORE_HAVE_LCMS2
#include <lcms2.h>
#include <xxhash.h>
#include <algorithm>
#include <array>
#include <climits>
#include <cstring>

namespace {

constexpr size_t kMinIccBytes = 128;
constexpr size_t kMaxIccBytes = 16ULL * 1024 * 1024;
constexpr size_t kCacheSlots = 8;

struct ThreadIccCache {
    struct Entry {
        uint64_t hash = 0;
        size_t size = 0;
        uint32_t kind = 0; // 0 = RGB, 1 = CMYK normal, 2 = CMYK Adobe-inverted
        cmsHTRANSFORM xform = nullptr;
        bool valid = false;
        uint64_t stamp = 0;
    };

    cmsHPROFILE srgb_profile = nullptr;
    std::array<Entry, kCacheSlots> entries{};
    uint64_t tick = 0;

    ~ThreadIccCache() {
        for (auto& e : entries) {
            if (e.xform) {
                cmsDeleteTransform(e.xform);
                e.xform = nullptr;
            }
        }
        if (srgb_profile) {
            cmsCloseProfile(srgb_profile);
            srgb_profile = nullptr;
        }
    }

    cmsHTRANSFORM get_to_srgb(const uint8_t* icc_data, size_t icc_size, uint32_t kind) {
        if (!srgb_profile) {
            srgb_profile = cmsCreate_sRGBProfile();
            if (!srgb_profile) return nullptr;
        }
        const uint64_t h = XXH3_64bits(icc_data, icc_size);
        for (auto& e : entries) {
            if (e.valid && e.hash == h && e.size == icc_size && e.kind == kind) {
                e.stamp = ++tick;
                return e.xform;
            }
        }

        cmsHPROFILE src = cmsOpenProfileFromMem(icc_data, static_cast<cmsUInt32Number>(icc_size));
        cmsHTRANSFORM xform = nullptr;
        if (src) {
            const cmsColorSpaceSignature cs = cmsGetColorSpace(src);
            if (kind == 0 && cs == cmsSigRgbData) {
                xform = cmsCreateTransform(src, TYPE_RGB_8, srgb_profile, TYPE_RGB_8,
                                           INTENT_PERCEPTUAL, cmsFLAGS_BLACKPOINTCOMPENSATION);
            } else if (kind != 0 && cs == cmsSigCmykData) {
                const cmsUInt32Number in_fmt = (kind == 2) ? TYPE_CMYK_8_REV : TYPE_CMYK_8;
                xform = cmsCreateTransform(src, in_fmt, srgb_profile, TYPE_RGB_8,
                                           INTENT_PERCEPTUAL, cmsFLAGS_BLACKPOINTCOMPENSATION);
            }
            cmsCloseProfile(src);
        }

        // Evict LRU slot (also cache negative lookups with xform == nullptr)
        size_t slot = 0;
        for (size_t i = 0; i < kCacheSlots; ++i) {
            if (!entries[i].valid) {
                slot = i;
                break;
            }
            if (entries[i].stamp < entries[slot].stamp) {
                slot = i;
            }
        }
        if (entries[slot].xform) {
            cmsDeleteTransform(entries[slot].xform);
        }
        entries[slot] = Entry{h, icc_size, kind, xform, true, ++tick};
        return xform;
    }
};

} // namespace

bool apply_icc_profile_to_srgb(const uint8_t* icc_data, size_t icc_size,
                               uint8_t* rgb_pixels, size_t pixel_count) {
    if (!icc_data || !rgb_pixels || pixel_count == 0) return false;
    if (icc_size < kMinIccBytes || icc_size > kMaxIccBytes) return false;

    static thread_local ThreadIccCache cache;
    cmsHTRANSFORM xform = cache.get_to_srgb(icc_data, icc_size, 0);
    if (!xform) return false;

    // Transform in chunks <= 16M pixels to stay well within cmsUInt32Number safely.
    constexpr size_t kChunkPixels = 16ULL * 1024 * 1024;
    size_t offset = 0;
    while (offset < pixel_count) {
        const size_t n = std::min(kChunkPixels, pixel_count - offset);
        uint8_t* ptr = rgb_pixels + offset * 3;
        cmsDoTransform(xform, ptr, ptr, static_cast<cmsUInt32Number>(n));
        offset += n;
    }
    return true;
}

bool apply_cmyk_icc_profile_to_srgb(const uint8_t* icc_data, size_t icc_size,
                                    const uint8_t* cmyk_pixels, uint8_t* rgb_out,
                                    size_t pixel_count, bool adobe_inverted) {
    if (!icc_data || !cmyk_pixels || !rgb_out || pixel_count == 0) return false;
    if (icc_size < kMinIccBytes || icc_size > kMaxIccBytes) return false;

    static thread_local ThreadIccCache cache;
    cmsHTRANSFORM xform = cache.get_to_srgb(icc_data, icc_size, adobe_inverted ? 2u : 1u);
    if (!xform) return false;

    constexpr size_t kChunkPixels = 16ULL * 1024 * 1024;
    size_t offset = 0;
    while (offset < pixel_count) {
        const size_t n = std::min(kChunkPixels, pixel_count - offset);
        cmsDoTransform(xform, cmyk_pixels + offset * 4, rgb_out + offset * 3,
                       static_cast<cmsUInt32Number>(n));
        offset += n;
    }
    return true;
}

#else

bool apply_icc_profile_to_srgb(const uint8_t*, size_t, uint8_t*, size_t) {
    return false;
}

bool apply_cmyk_icc_profile_to_srgb(const uint8_t*, size_t, const uint8_t*, uint8_t*, size_t, bool) {
    return false;
}

#endif
