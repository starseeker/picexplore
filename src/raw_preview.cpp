/*
 * raw_preview.cpp - Zero-dependency Camera RAW embedded JPEG preview extractor
 *
 * Supports TIFF/IFD-based Camera RAW formats (.dng, .cr2, .nef, .arw, .orf,
 * .rw2, .pef, .srw), Fujifilm .raf, and Canon ISO BMFF .cr3.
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

#include "raw_preview.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_set>

bool is_camera_raw_ext_lower(std::string_view ext) {
    return ext == "dng" || ext == "cr2" || ext == "cr3" || ext == "nef" ||
           ext == "arw" || ext == "orf" || ext == "rw2" || ext == "pef" ||
           ext == "srw" || ext == "raf";
}

namespace {

constexpr uint64_t kMaxPreviewBytes = 64ULL * 1024 * 1024;
constexpr uint64_t kMinPreviewBytes = 128;
constexpr int kMaxIfdDepth = 4;
constexpr int kMaxIfdVisits = 64;
constexpr int kMaxBoxDepth = 6;
constexpr int kMaxBoxes = 256;

struct RandomReader {
    virtual ~RandomReader() = default;
    virtual uint64_t size() const = 0;
    virtual bool read_at(uint64_t offset, uint8_t* dst, size_t len) const = 0;
};

struct MemoryReader final : RandomReader {
    const uint8_t* data = nullptr;
    size_t len = 0;
    MemoryReader(const uint8_t* d, size_t n) : data(d), len(n) {}
    uint64_t size() const override { return len; }
    bool read_at(uint64_t offset, uint8_t* dst, size_t n) const override {
        if (offset > len || n > len - offset) return false;
        if (n > 0) std::memcpy(dst, data + offset, n);
        return true;
    }
};

struct FileReader final : RandomReader {
    FILE* fp = nullptr;
    uint64_t total = 0;
    explicit FileReader(FILE* f) : fp(f) {
        if (fp) {
            if (std::fseek(fp, 0, SEEK_END) == 0) {
                long sz = std::ftell(fp);
                if (sz > 0) total = static_cast<uint64_t>(sz);
            }
        }
    }
    uint64_t size() const override { return total; }
    bool read_at(uint64_t offset, uint8_t* dst, size_t n) const override {
        if (!fp || offset > total || n > total - offset) return false;
        if (n == 0) return true;
        if (std::fseek(fp, static_cast<long>(offset), SEEK_SET) != 0) return false;
        return std::fread(dst, 1, n, fp) == n;
    }
};

inline uint16_t rd16(const uint8_t* p, bool le) {
    return le ? static_cast<uint16_t>(p[0] | (uint16_t(p[1]) << 8))
              : static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]);
}

inline uint32_t rd32(const uint8_t* p, bool le) {
    return le ? (uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24))
              : ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]));
}

inline uint64_t rd64_be(const uint8_t* p) {
    return (uint64_t(rd32(p, false)) << 32) | uint64_t(rd32(p + 4, false));
}

bool is_jpeg_at(const RandomReader& r, uint64_t offset, uint64_t length) {
    if (length < kMinPreviewBytes || length > kMaxPreviewBytes) return false;
    if (offset > r.size() || length > r.size() - offset) return false;
    uint8_t sig[3];
    if (!r.read_at(offset, sig, 3)) return false;
    return sig[0] == 0xFF && sig[1] == 0xD8 && sig[2] == 0xFF;
}

void consider_candidate(const RandomReader& r, uint64_t offset, uint64_t length, RawPreviewSlice& best) {
    if (length <= best.length) return;
    if (!is_jpeg_at(r, offset, length)) return;
    best.offset = offset;
    best.length = length;
}

// Reads a single scalar TIFF entry value (SHORT or LONG) at entry pointer e (12 bytes).
bool read_tiff_scalar(const RandomReader& r, uint64_t tiff_base, bool le, const uint8_t* e, uint32_t& val_out) {
    const uint16_t type = rd16(e + 2, le);
    const uint32_t count = rd32(e + 4, le);
    if (count == 0) return false;
    if (type == 3) { // SHORT (2 bytes)
        if (count == 1) {
            val_out = rd16(e + 8, le);
            return true;
        }
        uint8_t tmp[2];
        const uint64_t off = tiff_base + rd32(e + 8, le);
        if (!r.read_at(off, tmp, 2)) return false;
        val_out = rd16(tmp, le);
        return true;
    }
    if (type == 4 || type == 13) { // LONG or IFD (4 bytes)
        if (count == 1) {
            val_out = rd32(e + 8, le);
            return true;
        }
        uint8_t tmp[4];
        const uint64_t off = tiff_base + rd32(e + 8, le);
        if (!r.read_at(off, tmp, 4)) return false;
        val_out = rd32(tmp, le);
        return true;
    }
    return false;
}

// Reads up to max_n uint32 values from a TIFF LONG/IFD/SHORT tag.
void read_tiff_u32_array(const RandomReader& r, uint64_t tiff_base, bool le, const uint8_t* e,
                         std::vector<uint32_t>& out, size_t max_n = 16) {
    out.clear();
    const uint16_t type = rd16(e + 2, le);
    const uint32_t count = rd32(e + 4, le);
    if (count == 0) return;
    const size_t n = std::min<size_t>(count, max_n);
    if (type == 4 || type == 13) {
        if (count == 1) {
            out.push_back(rd32(e + 8, le));
            return;
        }
        const uint64_t off = tiff_base + rd32(e + 8, le);
        std::vector<uint8_t> buf(n * 4);
        if (!r.read_at(off, buf.data(), buf.size())) return;
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) out.push_back(rd32(buf.data() + i * 4, le));
    } else if (type == 3) {
        if (count <= 2) {
            for (size_t i = 0; i < n; ++i) out.push_back(rd16(e + 8 + i * 2, le));
            return;
        }
        const uint64_t off = tiff_base + rd32(e + 8, le);
        std::vector<uint8_t> buf(n * 2);
        if (!r.read_at(off, buf.data(), buf.size())) return;
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) out.push_back(rd16(buf.data() + i * 2, le));
    }
}

void walk_tiff_ifd(const RandomReader& r, uint64_t tiff_base, bool le, uint64_t ifd_rel_off,
                   int depth, std::unordered_set<uint64_t>& visited, int& visit_budget,
                   RawPreviewSlice& best, bool capture_orientation) {
    if (depth > kMaxIfdDepth || visit_budget <= 0) return;

    uint64_t cur_rel = ifd_rel_off;
    int chain_steps = 0;
    while (cur_rel != 0 && chain_steps < 16 && visit_budget > 0) {
        const uint64_t abs_off = tiff_base + cur_rel;
        if (abs_off >= r.size() || !visited.insert(abs_off).second) break;
        --visit_budget;
        ++chain_steps;

        uint8_t cnt_buf[2];
        if (!r.read_at(abs_off, cnt_buf, 2)) break;
        const uint16_t num_entries = rd16(cnt_buf, le);
        if (num_entries == 0 || num_entries > 512) break;

        const size_t entries_bytes = size_t(num_entries) * 12;
        std::vector<uint8_t> table(entries_bytes + 4);
        if (!r.read_at(abs_off + 2, table.data(), entries_bytes)) break;
        uint32_t next_ifd = 0;
        if (r.read_at(abs_off + 2 + entries_bytes, table.data() + entries_bytes, 4)) {
            next_ifd = rd32(table.data() + entries_bytes, le);
        }

        uint32_t strip_off = 0, strip_len = 0;
        bool has_strip_off = false, has_strip_len = false;
        uint32_t jpg_off = 0, jpg_len = 0;
        bool has_jpg_off = false, has_jpg_len = false;
        std::vector<uint32_t> child_ifds;

        for (uint16_t i = 0; i < num_entries; ++i) {
            const uint8_t* e = table.data() + size_t(i) * 12;
            const uint16_t tag = rd16(e, le);
            const uint16_t type = rd16(e + 2, le);
            const uint32_t count = rd32(e + 4, le);

            switch (tag) {
                case 0x0112: { // Orientation
                    uint32_t v = 0;
                    if (capture_orientation && chain_steps == 1 && depth == 0 &&
                        read_tiff_scalar(r, tiff_base, le, e, v) && v >= 1 && v <= 8) {
                        best.orientation = static_cast<int>(v);
                    }
                    break;
                }
                case 0x0111: { // StripOffsets
                    if (count == 1 && read_tiff_scalar(r, tiff_base, le, e, strip_off)) {
                        has_strip_off = true;
                    }
                    break;
                }
                case 0x0117: { // StripByteCounts
                    if (count == 1 && read_tiff_scalar(r, tiff_base, le, e, strip_len)) {
                        has_strip_len = true;
                    }
                    break;
                }
                case 0x0201: { // JPEGInterchangeFormat
                    if (read_tiff_scalar(r, tiff_base, le, e, jpg_off)) has_jpg_off = true;
                    break;
                }
                case 0x0202: { // JPEGInterchangeFormatLength
                    if (read_tiff_scalar(r, tiff_base, le, e, jpg_len)) has_jpg_len = true;
                    break;
                }
                case 0x002E: { // Panasonic RW2 JpgFromRaw (UNDEFINED byte array)
                    if ((type == 7 || type == 1) && count >= kMinPreviewBytes) {
                        const uint64_t off = tiff_base + rd32(e + 8, le);
                        consider_candidate(r, off, count, best);
                    }
                    break;
                }
                case 0x014A: { // SubIFDs
                    std::vector<uint32_t> subs;
                    read_tiff_u32_array(r, tiff_base, le, e, subs, 16);
                    for (uint32_t s : subs) {
                        if (s != 0) child_ifds.push_back(s);
                    }
                    break;
                }
                case 0x8769: { // ExifIFD
                    uint32_t v = 0;
                    if (read_tiff_scalar(r, tiff_base, le, e, v) && v != 0) child_ifds.push_back(v);
                    break;
                }
                default:
                    break;
            }
        }

        if (has_jpg_off && has_jpg_len) {
            consider_candidate(r, tiff_base + jpg_off, jpg_len, best);
        }
        if (has_strip_off && has_strip_len) {
            consider_candidate(r, tiff_base + strip_off, strip_len, best);
        }

        for (uint32_t child : child_ifds) {
            walk_tiff_ifd(r, tiff_base, le, child, depth + 1, visited, visit_budget, best, false);
        }

        cur_rel = next_ifd;
    }
}

bool parse_tiff_raw(const RandomReader& r, uint64_t base, RawPreviewSlice& out, bool capture_orientation) {
    uint8_t hdr[8];
    if (!r.read_at(base, hdr, 8)) return false;

    bool le = false;
    if (hdr[0] == 'I' && hdr[1] == 'I') {
        le = true;
    } else if (hdr[0] == 'M' && hdr[1] == 'M') {
        le = false;
    } else {
        return false;
    }

    const uint16_t magic = rd16(hdr + 2, le);
    // Standard TIFF (42), Panasonic RW2 (85 / 0x0055), Olympus ORF ('RO' = 0x4F52 / 'RS' = 0x5352)
    if (magic != 42 && magic != 0x0055 && magic != 0x4F52 && magic != 0x5352) {
        return false;
    }

    const uint32_t first_ifd = rd32(hdr + 4, le);
    if (first_ifd == 0) return false;

    std::unordered_set<uint64_t> visited;
    int budget = kMaxIfdVisits;
    walk_tiff_ifd(r, base, le, first_ifd, 0, visited, budget, out, capture_orientation);
    return bool(out);
}

bool parse_raf_raw(const RandomReader& r, RawPreviewSlice& out) {
    uint8_t hdr[0x60];
    if (!r.read_at(0, hdr, sizeof(hdr))) return false;
    if (std::memcmp(hdr, "FUJIFILMCCD-RAW ", 16) != 0) return false;
    const uint32_t jpeg_off = rd32(hdr + 0x54, false);
    const uint32_t jpeg_len = rd32(hdr + 0x58, false);
    consider_candidate(r, jpeg_off, jpeg_len, out);
    return bool(out);
}

// Canon CR3 UUID for Canon container boxes: 85c0b687-820f-11e0-8111-f4ce462b6a48
static const uint8_t kCanonMoovUuid[16] = {
    0x85, 0xC0, 0xB6, 0x87, 0x82, 0x0F, 0x11, 0xE0,
    0x81, 0x11, 0xF4, 0xCE, 0x46, 0x2B, 0x6A, 0x48
};
// Canon CR3 UUID for preview box: eaf42b5e-1c98-4b88-b9fb-b7dc406e4d16
static const uint8_t kCanonPrvwUuid[16] = {
    0xEA, 0xF4, 0x2B, 0x5E, 0x1C, 0x98, 0x4B, 0x88,
    0xB9, 0xFB, 0xB7, 0xDC, 0x40, 0x6E, 0x4D, 0x16
};

void walk_cr3_boxes(const RandomReader& r, uint64_t start, uint64_t end,
                    int depth, int& box_budget, RawPreviewSlice& out) {
    if (depth > kMaxBoxDepth || box_budget <= 0) return;
    uint64_t pos = start;
    while (pos + 8 <= end && box_budget > 0) {
        --box_budget;
        uint8_t bhdr[16];
        if (!r.read_at(pos, bhdr, 8)) break;
        uint64_t box_size = rd32(bhdr, false);
        uint64_t hdr_len = 8;
        if (box_size == 1) {
            if (pos + 16 > end || !r.read_at(pos + 8, bhdr + 8, 8)) break;
            box_size = rd64_be(bhdr + 8);
            hdr_len = 16;
        } else if (box_size == 0) {
            box_size = end - pos;
        }
        if (box_size < hdr_len || pos + box_size > end) break;

        const uint64_t payload_start = pos + hdr_len;
        const uint64_t payload_end = pos + box_size;
        const uint64_t payload_len = payload_end - payload_start;

        if (std::memcmp(bhdr + 4, "moov", 4) == 0) {
            walk_cr3_boxes(r, payload_start, payload_end, depth + 1, box_budget, out);
        } else if (std::memcmp(bhdr + 4, "uuid", 4) == 0 && payload_len > 16) {
            uint8_t uuid[16];
            if (r.read_at(payload_start, uuid, 16)) {
                if (std::memcmp(uuid, kCanonMoovUuid, 16) == 0) {
                    walk_cr3_boxes(r, payload_start + 16, payload_end, depth + 1, box_budget, out);
                } else if (std::memcmp(uuid, kCanonPrvwUuid, 16) == 0 && payload_len > 24) {
                    // Canon preview UUID has 8-byte header followed by PRVW box
                    walk_cr3_boxes(r, payload_start + 24, payload_end, depth + 1, box_budget, out);
                    walk_cr3_boxes(r, payload_start + 16, payload_end, depth + 1, box_budget, out);
                }
            }
        } else if (std::memcmp(bhdr + 4, "PRVW", 4) == 0 || std::memcmp(bhdr + 4, "THMB", 4) == 0) {
            // Scan first 32 bytes of payload for JPEG SOI (FF D8 FF)
            uint8_t probe[32];
            const size_t probe_len = static_cast<size_t>(std::min<uint64_t>(payload_len, sizeof(probe)));
            if (probe_len >= 4 && r.read_at(payload_start, probe, probe_len)) {
                for (size_t i = 0; i + 3 <= probe_len; ++i) {
                    if (probe[i] == 0xFF && probe[i + 1] == 0xD8 && probe[i + 2] == 0xFF) {
                        uint64_t jlen = payload_len - i;
                        if (i >= 4) {
                            const uint32_t declared = rd32(probe + i - 4, false);
                            if (declared >= kMinPreviewBytes && declared <= jlen) {
                                jlen = declared;
                            }
                        }
                        consider_candidate(r, payload_start + i, jlen, out);
                        break;
                    }
                }
            }
        } else if (std::memcmp(bhdr + 4, "CMT1", 4) == 0 && payload_len >= 16) {
            // Canon EXIF IFD0 TIFF header — extract EXIF orientation
            RawPreviewSlice tmp;
            parse_tiff_raw(r, payload_start, tmp, true);
            if (tmp.orientation >= 1 && tmp.orientation <= 8 && out.orientation == 1) {
                out.orientation = tmp.orientation;
            }
        }

        pos += box_size;
    }
}

bool parse_cr3_raw(const RandomReader& r, RawPreviewSlice& out) {
    uint8_t hdr[16];
    if (!r.read_at(0, hdr, 12)) return false;
    if (std::memcmp(hdr + 4, "ftyp", 4) != 0) return false;
    if (std::memcmp(hdr + 8, "crx ", 4) != 0) return false;
    int budget = kMaxBoxes;
    walk_cr3_boxes(r, 0, r.size(), 0, budget, out);
    return bool(out);
}

bool locate_raw_impl(const RandomReader& r, RawPreviewSlice& out) {
    out = {};
    if (r.size() < 32) return false;
    uint8_t sig[16];
    if (!r.read_at(0, sig, sizeof(sig))) return false;

    if (std::memcmp(sig, "FUJIFILMCCD-RAW ", 16) == 0) {
        return parse_raf_raw(r, out);
    }
    if (std::memcmp(sig + 4, "ftyp", 4) == 0 && std::memcmp(sig + 8, "crx ", 4) == 0) {
        return parse_cr3_raw(r, out);
    }
    if ((sig[0] == 'I' && sig[1] == 'I') || (sig[0] == 'M' && sig[1] == 'M')) {
        return parse_tiff_raw(r, 0, out, true);
    }
    return false;
}

} // namespace

bool locate_raw_jpeg_preview_file(const std::string& path, RawPreviewSlice& out) {
    out = {};
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    FileReader reader(fp);
    const bool ok = locate_raw_impl(reader, out);
    std::fclose(fp);
    return ok;
}

bool locate_raw_jpeg_preview_memory(const uint8_t* data, size_t size, RawPreviewSlice& out) {
    out = {};
    if (!data || size < 32) return false;
    MemoryReader reader(data, size);
    return locate_raw_impl(reader, out);
}

bool extract_raw_jpeg_preview_file(const std::string& path, std::vector<uint8_t>& jpeg_out, int& orientation_out) {
    jpeg_out.clear();
    orientation_out = 1;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    FileReader reader(fp);
    RawPreviewSlice slice;
    bool ok = locate_raw_impl(reader, slice);
    if (ok) {
        orientation_out = slice.orientation;
        jpeg_out.resize(static_cast<size_t>(slice.length));
        ok = reader.read_at(slice.offset, jpeg_out.data(), jpeg_out.size());
        if (!ok) jpeg_out.clear();
    }
    std::fclose(fp);
    return ok;
}
