#include "pdf_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <jpeglib.h>
#include <png.h>
#include <setjmp.h>
#include <sstream>
#include <tiffio.h>
#include <zlib.h>

#include "stb_image_resize2.h"

#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif

#ifdef PICEXPLORE_HAVE_JBIG2
#include "jbig2/JBig2_Context.h"
#include "jbig2/JBig2_Image.h"
#include "support/module.h"
#endif

namespace pdf_internal {

// -----------------------------------------------------------------------------
// Stream Filter Pipeline (ASCIIHex, ASCII85, RunLength, Flate, LZW, Predictors)
// -----------------------------------------------------------------------------

bool decode_ascii_hex(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(in.size() / 2);
    int hi = -1;
    for (uint8_t c : in) {
        if (c == '>') break;
        if (is_pdf_ws(c)) continue;
        int d = hex_digit(c);
        if (d < 0) continue;
        if (hi < 0) {
            hi = d;
        } else {
            out.push_back(static_cast<uint8_t>((hi << 4) | d));
            hi = -1;
        }
    }
    if (hi >= 0) out.push_back(static_cast<uint8_t>(hi << 4));
    return true;
}

bool decode_ascii85(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(in.size());
    uint32_t group[5];
    int count = 0;
    for (size_t i = 0; i < in.size(); ++i) {
        uint8_t c = in[i];
        if (is_pdf_ws(c)) continue;
        if (c == '~') break;
        if (c == 'z' && count == 0) {
            out.insert(out.end(), 4, 0);
            continue;
        }
        if (c < '!' || c > 'u') return false;
        group[count++] = static_cast<uint32_t>(c - '!');
        if (count == 5) {
            uint64_t val = 0;
            for (int k = 0; k < 5; ++k) val = val * 85ULL + group[k];
            if (val > 0xFFFFFFFFULL) return false;
            out.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
            out.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(val & 0xFF));
            count = 0;
        }
    }
    if (count > 1) {
        for (int k = count; k < 5; ++k) group[k] = 84;
        uint64_t val = 0;
        for (int k = 0; k < 5; ++k) val = val * 85ULL + group[k];
        if (val > 0xFFFFFFFFULL) return false;
        for (int k = 0; k < count - 1; ++k) {
            out.push_back(static_cast<uint8_t>((val >> (24 - 8 * k)) & 0xFF));
        }
    }
    return true;
}

bool decode_run_length(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    out.clear();
    size_t i = 0;
    while (i < in.size()) {
        uint8_t len = in[i++];
        if (len == 128) break;
        if (len < 128) {
            size_t n = static_cast<size_t>(len) + 1;
            if (i + n > in.size() || out.size() + n > MAX_DECOMP_BYTES) return false;
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(i),
                       in.begin() + static_cast<std::ptrdiff_t>(i + n));
            i += n;
        } else {
            size_t n = 257 - static_cast<size_t>(len);
            if (i >= in.size() || out.size() + n > MAX_DECOMP_BYTES) return false;
            uint8_t val = in[i++];
            out.insert(out.end(), n, val);
        }
    }
    return true;
}

bool decode_flate_raw(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, int window_bits) {
    out.clear();
    if (in.empty()) return true;
    z_stream zs{};
    if (inflateInit2(&zs, window_bits) != Z_OK) return false;

    zs.next_in = const_cast<Bytef*>(in.data());
    zs.avail_in = static_cast<uInt>(std::min<size_t>(in.size(), 0xFFFFFFFFU));
    size_t in_offset = zs.avail_in;

    uint8_t chunk[32768];
    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        if (zs.avail_in == 0 && in_offset < in.size()) {
            size_t rem = in.size() - in_offset;
            zs.next_in = const_cast<Bytef*>(in.data() + in_offset);
            zs.avail_in = static_cast<uInt>(std::min<size_t>(rem, 0xFFFFFFFFU));
            in_offset += zs.avail_in;
        }
        zs.next_out = chunk;
        zs.avail_out = sizeof(chunk);
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            inflateEnd(&zs);
            return !out.empty() && ret == Z_DATA_ERROR; // Accept partial streams occasionally truncated in old PDFs
        }
        size_t have = sizeof(chunk) - zs.avail_out;
        if (have > 0) {
            if (out.size() + have > MAX_DECOMP_BYTES) {
                inflateEnd(&zs);
                return false;
            }
            out.insert(out.end(), chunk, chunk + have);
        }
        if (ret == Z_BUF_ERROR) break;
    }
    inflateEnd(&zs);
    return true;
}

bool decode_flate(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    if (decode_flate_raw(in, out, MAX_WBITS)) return true;
    return decode_flate_raw(in, out, -MAX_WBITS);
}

bool decode_lzw(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, int early_change) {
    out.clear();
    size_t bit_pos = 0;
    const size_t total_bits = in.size() * 8;

    auto read_bits = [&](int nbits) -> int {
        if (bit_pos + static_cast<size_t>(nbits) > total_bits) return -1;
        int val = 0;
        for (int i = 0; i < nbits; ++i) {
            size_t byte_idx = (bit_pos + static_cast<size_t>(i)) >> 3;
            int bit_idx = 7 - static_cast<int>((bit_pos + static_cast<size_t>(i)) & 7);
            val = (val << 1) | ((in[byte_idx] >> bit_idx) & 1);
        }
        bit_pos += static_cast<size_t>(nbits);
        return val;
    };

    std::vector<std::vector<uint8_t>> table;
    auto reset_table = [&]() {
        table.clear();
        table.reserve(4096);
        for (int i = 0; i < 256; ++i) table.push_back({static_cast<uint8_t>(i)});
        table.push_back({}); // 256 = Clear
        table.push_back({}); // 257 = EOD
    };

    reset_table();
    int code_bits = 9;
    int prev_code = -1;

    while (true) {
        int code = read_bits(code_bits);
        if (code < 0 || code == 257) break;
        if (code == 256) {
            reset_table();
            code_bits = 9;
            prev_code = -1;
            continue;
        }
        std::vector<uint8_t> entry;
        if (code < static_cast<int>(table.size())) {
            entry = table[static_cast<size_t>(code)];
        } else if (code == static_cast<int>(table.size()) && prev_code >= 0 &&
                   prev_code < static_cast<int>(table.size()) && !table[static_cast<size_t>(prev_code)].empty()) {
            entry = table[static_cast<size_t>(prev_code)];
            entry.push_back(entry[0]);
        } else {
            return false;
        }

        if (out.size() + entry.size() > MAX_DECOMP_BYTES) return false;
        out.insert(out.end(), entry.begin(), entry.end());

        if (prev_code >= 0 && table.size() < 4096) {
            std::vector<uint8_t> next_ent = table[static_cast<size_t>(prev_code)];
            if (!entry.empty()) next_ent.push_back(entry[0]);
            table.push_back(std::move(next_ent));

            const size_t threshold = (1ULL << code_bits) - static_cast<size_t>(early_change ? 1 : 0);
            if (table.size() >= threshold && code_bits < 12) {
                ++code_bits;
            }
        }
        prev_code = code;
    }
    return true;
}

uint8_t paeth_predictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = std::abs(p - a);
    int pb = std::abs(p - b);
    int pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return static_cast<uint8_t>(a);
    if (pb <= pc) return static_cast<uint8_t>(b);
    return static_cast<uint8_t>(c);
}

bool apply_pdf_predictor(std::vector<uint8_t>& buf, int predictor, int colors, int bpc, int columns) {
    if (predictor <= 1) return true;
    colors = std::clamp(colors, 1, 16);
    bpc = (bpc == 1 || bpc == 2 || bpc == 4 || bpc == 8 || bpc == 16) ? bpc : 8;
    columns = std::max(1, columns);

    const size_t row_bytes = (static_cast<size_t>(columns) * colors * bpc + 7) / 8;
    const size_t bpp = std::max<size_t>(1, (static_cast<size_t>(colors) * bpc + 7) / 8);

    if (predictor == 2) {
        // TIFF Predictor 2 (horizontal differencing)
        const size_t rows = buf.size() / row_bytes;
        for (size_t r = 0; r < rows; ++r) {
            uint8_t* row = buf.data() + r * row_bytes;
            if (bpc == 8) {
                for (size_t x = bpp; x < row_bytes; ++x) {
                    row[x] = static_cast<uint8_t>(row[x] + row[x - bpp]);
                }
            } else if (bpc == 16) {
                for (size_t x = static_cast<size_t>(colors); x < static_cast<size_t>(columns) * colors; ++x) {
                    size_t o = x * 2;
                    size_t p = (x - colors) * 2;
                    uint16_t cur = static_cast<uint16_t>((row[o] << 8) | row[o + 1]);
                    uint16_t prv = static_cast<uint16_t>((row[p] << 8) | row[p + 1]);
                    uint16_t sum = static_cast<uint16_t>(cur + prv);
                    row[o] = static_cast<uint8_t>(sum >> 8);
                    row[o + 1] = static_cast<uint8_t>(sum & 0xFF);
                }
            }
        }
        return true;
    }

    if (predictor >= 10 && predictor <= 15) {
        // PNG predictors: 1 filter-type byte per row
        const size_t stride = row_bytes + 1;
        if (stride == 0) return false;
        const size_t rows = buf.size() / stride;
        std::vector<uint8_t> out(rows * row_bytes, 0);
        std::vector<uint8_t> prev(row_bytes, 0);

        for (size_t r = 0; r < rows; ++r) {
            const uint8_t* src = buf.data() + r * stride;
            const uint8_t ftype = src[0];
            const uint8_t* raw = src + 1;
            uint8_t* dst = out.data() + r * row_bytes;

            for (size_t x = 0; x < row_bytes; ++x) {
                uint8_t left = (x >= bpp) ? dst[x - bpp] : 0;
                uint8_t up = prev[x];
                uint8_t up_left = (x >= bpp) ? prev[x - bpp] : 0;
                switch (ftype) {
                    case 0: dst[x] = raw[x]; break;
                    case 1: dst[x] = static_cast<uint8_t>(raw[x] + left); break;
                    case 2: dst[x] = static_cast<uint8_t>(raw[x] + up); break;
                    case 3: dst[x] = static_cast<uint8_t>(raw[x] + ((int(left) + int(up)) >> 1)); break;
                    case 4: dst[x] = static_cast<uint8_t>(raw[x] + paeth_predictor(left, up, up_left)); break;
                    default: dst[x] = raw[x]; break;
                }
            }
            std::memcpy(prev.data(), dst, row_bytes);
        }
        buf = std::move(out);
        return true;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Image Codec Decoders (JPEG via libjpeg-turbo, CCITT via libtiff, JP2 via OpenJPEG)
// -----------------------------------------------------------------------------

struct JpegMemErr {
    jpeg_error_mgr pub;
    jmp_buf env;
};

void jpeg_mem_error_exit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<JpegMemErr*>(cinfo->err);
    longjmp(err->env, 1);
}

void jpeg_mem_output_message(j_common_ptr) {}

bool decode_pdf_jpeg(const uint8_t* data, size_t size,
                     int target_w, int target_h,
                     bool invert_cmyk_default,
                     const std::vector<double>& decode_arr,
                     std::vector<uint8_t>& rgb_out,
                     int& out_w, int& out_h,
                     const std::atomic<bool>* cancelled) {
    if (!data || size < 4) return false;
    jpeg_decompress_struct cinfo{};
    JpegMemErr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_mem_error_exit;
    jerr.pub.output_message = jpeg_mem_output_message;

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(size));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    unsigned int scale = 1;
    if (target_w > 0 && target_h > 0) {
        while (scale < 8 &&
               (cinfo.image_width / (scale * 2)) >= static_cast<unsigned int>(target_w) &&
               (cinfo.image_height / (scale * 2)) >= static_cast<unsigned int>(target_h)) {
            scale *= 2;
        }
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = scale;

    const bool is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;

    jpeg_start_decompress(&cinfo);
    out_w = static_cast<int>(cinfo.output_width);
    out_h = static_cast<int>(cinfo.output_height);
    if (out_w <= 0 || out_h <= 0 || static_cast<uint64_t>(out_w) * out_h > MAX_DECODE_PIXELS) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    const bool invert_cmyk = (decode_arr.size() >= 8)
        ? (decode_arr[0] > decode_arr[1])
        : invert_cmyk_default;

    rgb_out.resize(static_cast<size_t>(out_w) * out_h * 3);
    if (is_cmyk) {
        std::vector<uint8_t> row_buf(static_cast<size_t>(out_w) * 4);
        while (cinfo.output_scanline < cinfo.output_height) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                jpeg_destroy_decompress(&cinfo);
                return false;
            }
            JSAMPROW rptr = row_buf.data();
            const uint32_t y = cinfo.output_scanline;
            jpeg_read_scanlines(&cinfo, &rptr, 1);
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * out_w * 3;
            for (int x = 0; x < out_w; ++x) {
                int c = row_buf[static_cast<size_t>(x) * 4 + 0];
                int m = row_buf[static_cast<size_t>(x) * 4 + 1];
                int yv = row_buf[static_cast<size_t>(x) * 4 + 2];
                int k = row_buf[static_cast<size_t>(x) * 4 + 3];
                if (invert_cmyk) {
                    // Adobe/Photoshop inverted CMYK (255 = 0% ink)
                    dst[x * 3 + 0] = static_cast<uint8_t>((c * k) / 255);
                    dst[x * 3 + 1] = static_cast<uint8_t>((m * k) / 255);
                    dst[x * 3 + 2] = static_cast<uint8_t>((yv * k) / 255);
                } else {
                    dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                    dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                    dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
                }
            }
        }
    } else {
        while (cinfo.output_scanline < cinfo.output_height) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                jpeg_destroy_decompress(&cinfo);
                return false;
            }
            JSAMPROW rptr = rgb_out.data() + static_cast<size_t>(cinfo.output_scanline) * out_w * 3;
            jpeg_read_scanlines(&cinfo, &rptr, 1);
        }
        if (decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]) {
            for (auto& b : rgb_out) b = static_cast<uint8_t>(255 - b);
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

bool stream_pdf_jpeg_rows(const uint8_t* data, size_t size,
                          bool invert_cmyk_default,
                          const std::vector<double>& decode_arr,
                          int& out_w, int& out_h,
                          const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                          const std::atomic<bool>* cancelled) {
    if (!data || size < 4) return false;
    jpeg_decompress_struct cinfo{};
    JpegMemErr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_mem_error_exit;
    jerr.pub.output_message = jpeg_mem_output_message;

    std::vector<uint8_t> rgb_row;
    std::vector<uint8_t> cmyk_row;

    if (setjmp(jerr.env)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(size));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    const bool is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;

    jpeg_start_decompress(&cinfo);
    out_w = static_cast<int>(cinfo.output_width);
    out_h = static_cast<int>(cinfo.output_height);
    if (out_w <= 0 || out_h <= 0 || out_w > MAX_IMAGE_DIM || out_h > MAX_IMAGE_DIM) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    const bool invert_cmyk = (decode_arr.size() >= 8)
        ? (decode_arr[0] > decode_arr[1])
        : invert_cmyk_default;
    const bool invert_rgb = (!is_cmyk && decode_arr.size() >= 2 && decode_arr[0] > decode_arr[1]);

    rgb_row.resize(static_cast<size_t>(out_w) * 3);
    if (is_cmyk) cmyk_row.resize(static_cast<size_t>(out_w) * 4);

    bool ok = true;
    while (cinfo.output_scanline < cinfo.output_height) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            ok = false;
            break;
        }
        const int y = static_cast<int>(cinfo.output_scanline);
        if (is_cmyk) {
            JSAMPROW rptr = cmyk_row.data();
            jpeg_read_scanlines(&cinfo, &rptr, 1);
            for (int x = 0; x < out_w; ++x) {
                int c = cmyk_row[static_cast<size_t>(x) * 4 + 0];
                int m = cmyk_row[static_cast<size_t>(x) * 4 + 1];
                int yv = cmyk_row[static_cast<size_t>(x) * 4 + 2];
                int k = cmyk_row[static_cast<size_t>(x) * 4 + 3];
                if (invert_cmyk) {
                    rgb_row[x * 3 + 0] = static_cast<uint8_t>((c * k) / 255);
                    rgb_row[x * 3 + 1] = static_cast<uint8_t>((m * k) / 255);
                    rgb_row[x * 3 + 2] = static_cast<uint8_t>((yv * k) / 255);
                } else {
                    rgb_row[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                    rgb_row[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                    rgb_row[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
                }
            }
        } else {
            JSAMPROW rptr = rgb_row.data();
            jpeg_read_scanlines(&cinfo, &rptr, 1);
            if (invert_rgb) {
                for (auto& b : rgb_row) b = static_cast<uint8_t>(255 - b);
            }
        }
        if (!row_cb(y, rgb_row.data())) {
            ok = false;
            break;
        }
    }

    if (ok) jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return ok;
}

// Wrap a raw PDF CCITTFaxDecode stream in an in-memory TIFF container and decode via libtiff.
struct MemTiff {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

tsize_t mem_tiff_read(thandle_t h, tdata_t buf, tsize_t size) {
    auto* m = reinterpret_cast<MemTiff*>(h);
    if (m->pos >= m->size) return 0;
    size_t n = std::min<size_t>(static_cast<size_t>(size), m->size - m->pos);
    std::memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return static_cast<tsize_t>(n);
}
tsize_t mem_tiff_write(thandle_t, tdata_t, tsize_t) { return -1; }
toff_t mem_tiff_seek(thandle_t h, toff_t off, int whence) {
    auto* m = reinterpret_cast<MemTiff*>(h);
    int64_t next = 0;
    if (whence == SEEK_SET) next = static_cast<int64_t>(off);
    else if (whence == SEEK_CUR) next = static_cast<int64_t>(m->pos) + static_cast<int64_t>(off);
    else if (whence == SEEK_END) next = static_cast<int64_t>(m->size) + static_cast<int64_t>(off);
    if (next < 0) return static_cast<toff_t>(-1);
    m->pos = std::min<size_t>(static_cast<size_t>(next), m->size);
    return static_cast<toff_t>(m->pos);
}
int mem_tiff_close(thandle_t) { return 0; }
toff_t mem_tiff_size(thandle_t h) { return static_cast<toff_t>(reinterpret_cast<MemTiff*>(h)->size); }
int mem_tiff_map(thandle_t, tdata_t*, toff_t*) { return 0; }
void mem_tiff_unmap(thandle_t, tdata_t, toff_t) {}

bool stream_pdf_ccitt_rows(const std::vector<uint8_t>& raw_ccitt,
                           int width, int height,
                           int k_param, bool black_is_1, bool end_of_line, bool encoded_byte_align,
                           bool invert_decode,
                           const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                           const std::atomic<bool>* cancelled) {
    if (raw_ccitt.empty() || width <= 0 || height <= 0 || width > MAX_IMAGE_DIM || height > MAX_IMAGE_DIM) {
        return false;
    }

    // Build a minimal little-endian TIFF file wrapping the raw CCITT strip.
    std::vector<uint8_t> tif_bytes;
    auto push16 = [&](uint16_t v) {
        tif_bytes.push_back(static_cast<uint8_t>(v & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>(v >> 8));
    };
    auto push32 = [&](uint32_t v) {
        tif_bytes.push_back(static_cast<uint8_t>(v & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        tif_bytes.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    };
    auto push_tag = [&](uint16_t tag, uint16_t type, uint32_t count, uint32_t val) {
        push16(tag);
        push16(type);
        push32(count);
        push32(val);
    };

    const uint16_t compression = (k_param < 0) ? COMPRESSION_CCITTFAX4 : COMPRESSION_CCITTFAX3;
    const uint16_t photometric = PHOTOMETRIC_MINISWHITE;
    const bool has_t4_opts = (compression == COMPRESSION_CCITTFAX3);
    const uint16_t num_tags = has_t4_opts ? 10 : 9;
    const uint32_t ifd_offset = 8;
    const uint32_t strip_offset = ifd_offset + 2 + static_cast<uint32_t>(num_tags) * 12 + 4;

    tif_bytes.reserve(strip_offset + raw_ccitt.size());
    tif_bytes.push_back('I');
    tif_bytes.push_back('I');
    push16(42);
    push32(ifd_offset);

    push16(num_tags);
    push_tag(256, 4, 1, static_cast<uint32_t>(width));
    push_tag(257, 4, 1, static_cast<uint32_t>(height));
    push_tag(258, 3, 1, 1);
    push_tag(259, 3, 1, compression);
    push_tag(262, 3, 1, photometric);
    push_tag(266, 3, 1, 1);
    push_tag(273, 4, 1, strip_offset);
    push_tag(278, 4, 1, static_cast<uint32_t>(height));
    push_tag(279, 4, 1, static_cast<uint32_t>(raw_ccitt.size()));
    if (has_t4_opts) {
        uint32_t t4 = 0;
        if (k_param > 0) t4 |= GROUP3OPT_2DENCODING;
        if (encoded_byte_align) t4 |= GROUP3OPT_FILLBITS;
        (void)end_of_line;
        push_tag(292, 4, 1, t4);
    }
    push32(0);
    tif_bytes.insert(tif_bytes.end(), raw_ccitt.begin(), raw_ccitt.end());

    TIFFSetWarningHandler(nullptr);
    TIFFSetErrorHandler(nullptr);

    MemTiff mem{tif_bytes.data(), tif_bytes.size(), 0};
    TIFF* tif = TIFFClientOpen("pdf-ccitt", "r", reinterpret_cast<thandle_t>(&mem),
                               mem_tiff_read, mem_tiff_write, mem_tiff_seek,
                               mem_tiff_close, mem_tiff_size, mem_tiff_map, mem_tiff_unmap);
    if (!tif) return false;

    const tsize_t scanline_sz = TIFFScanlineSize(tif);
    if (scanline_sz <= 0) {
        TIFFClose(tif);
        return false;
    }

    std::vector<uint8_t> row_buf(static_cast<size_t>(scanline_sz));
    std::vector<uint8_t> rgb_row(static_cast<size_t>(width) * 3, 255);
    bool truncated = false;
    bool ok = true;

    for (int y = 0; y < height; ++y) {
        if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
            ok = false;
            break;
        }
        if (!truncated) {
            if (TIFFReadScanline(tif, row_buf.data(), static_cast<uint32_t>(y), 0) < 0) {
                truncated = true;
                std::fill(rgb_row.begin(), rgb_row.end(), 255);
            } else {
                for (int x = 0; x < width; ++x) {
                    const bool ccitt_black = ((row_buf[static_cast<size_t>(x) >> 3] >> (7 - (x & 7))) & 1) != 0;
                    const bool sample_bit = black_is_1 ? ccitt_black : !ccitt_black;
                    const bool is_white = sample_bit ^ invert_decode;
                    const uint8_t v = is_white ? 255 : 0;
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = v;
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = v;
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = v;
                }
            }
        }
        if (!row_cb(y, rgb_row.data())) {
            ok = false;
            break;
        }
    }

    TIFFClose(tif);
    return ok;
}

bool decode_pdf_ccitt(const std::vector<uint8_t>& raw_ccitt,
                      int width, int height,
                      int k_param, bool black_is_1, bool end_of_line, bool encoded_byte_align,
                      bool invert_decode,
                      int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out,
                      int& out_w, int& out_h,
                      const std::atomic<bool>* cancelled) {
    if (raw_ccitt.empty() || width <= 0 || height <= 0) return false;
    const bool downscale = (target_w > 0 && target_h > 0 && (width > target_w || height > target_h));
    if (downscale) {
        const double sc = std::min({1.0, static_cast<double>(target_w) / width, static_cast<double>(target_h) / height});
        out_w = std::max(1, static_cast<int>(std::round(width * sc)));
        out_h = std::max(1, static_cast<int>(std::round(height * sc)));
        if (static_cast<uint64_t>(out_w) * out_h > MAX_DECODE_PIXELS) return false;
        rgb_out.resize(static_cast<size_t>(out_w) * out_h * 3);

        // Box-average grayscale accumulator for O(width) streaming thumbnail decode.
        std::vector<uint64_t> sums(static_cast<size_t>(out_w) * 2, 0);
        int cur_ty = 0;
        auto flush_row = [&](int ty) {
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(ty) * out_w * 3;
            for (int tx = 0; tx < out_w; ++tx) {
                const uint64_t cnt = sums[static_cast<size_t>(tx) * 2 + 1];
                const uint8_t v = cnt ? static_cast<uint8_t>(sums[static_cast<size_t>(tx) * 2] / cnt) : 255;
                dst[tx * 3 + 0] = v;
                dst[tx * 3 + 1] = v;
                dst[tx * 3 + 2] = v;
            }
            std::fill(sums.begin(), sums.end(), 0);
        };

        bool ok = stream_pdf_ccitt_rows(raw_ccitt, width, height, k_param, black_is_1, end_of_line,
                                        encoded_byte_align, invert_decode,
            [&](int y, const uint8_t* rgb_row) -> bool {
                const int ty = std::min(out_h - 1, static_cast<int>((static_cast<int64_t>(y) * out_h) / height));
                if (ty != cur_ty) {
                    flush_row(cur_ty);
                    cur_ty = ty;
                }
                for (int x = 0; x < width; ++x) {
                    const int tx = std::min(out_w - 1, static_cast<int>((static_cast<int64_t>(x) * out_w) / width));
                    sums[static_cast<size_t>(tx) * 2 + 0] += rgb_row[static_cast<size_t>(x) * 3];
                    sums[static_cast<size_t>(tx) * 2 + 1] += 1;
                }
                return true;
            }, cancelled);
        if (!ok) return false;
        flush_row(cur_ty);
        return true;
    }

    if (static_cast<uint64_t>(width) * height > MAX_DECODE_PIXELS) return false;
    out_w = width;
    out_h = height;
    rgb_out.resize(static_cast<size_t>(width) * height * 3);
    return stream_pdf_ccitt_rows(raw_ccitt, width, height, k_param, black_is_1, end_of_line,
                                 encoded_byte_align, invert_decode,
        [&](int y, const uint8_t* rgb_row) -> bool {
            std::memcpy(rgb_out.data() + static_cast<size_t>(y) * width * 3, rgb_row, static_cast<size_t>(width) * 3);
            return true;
        }, cancelled);
}

#ifdef PICEXPLORE_HAVE_JBIG2
bool decode_pdf_jbig2_bitmap(const uint8_t* data, size_t size,
                             const uint8_t* globals, size_t globals_size,
                             int width, int height,
                             std::vector<uint8_t>& bitmap_out, int& stride_out) {
    if (!data || size == 0 || width <= 0 || height <= 0 ||
        width > MAX_IMAGE_DIM || height > MAX_IMAGE_DIM) {
        return false;
    }
    const int stride = ((width + 31) >> 5) << 2;
    const uint64_t total_bytes = static_cast<uint64_t>(stride) * static_cast<uint64_t>(height);
    if (stride <= 0 || total_bytes == 0 || total_bytes > 104857600ULL) {
        return false;
    }
    bitmap_out.assign(static_cast<size_t>(total_bytes), 0);
    stride_out = stride;

    JBig2Module module;
    FX_BYTE* g_ptr = (globals && globals_size > 0) ? const_cast<FX_BYTE*>(globals) : nullptr;
    const FX_DWORD g_len = (globals && globals_size > 0) ? static_cast<FX_DWORD>(globals_size) : 0;
    CJBig2_Context* ctx = CJBig2_Context::CreateContext(
        &module, g_ptr, g_len,
        const_cast<FX_BYTE*>(data), static_cast<FX_DWORD>(size),
        JBIG2_EMBED_STREAM, nullptr);
    if (!ctx) return false;

    const FX_INT32 ret = ctx->getFirstPage(bitmap_out.data(), width, height, stride, nullptr);
    const FXCODEC_STATUS status = ctx->GetProcessiveStatus();
    CJBig2_Context::DestroyContext(ctx);
    return (ret == JBIG2_SUCCESS && status != FXCODEC_STATUS_ERROR);
}

bool decode_pdf_jbig2(const uint8_t* data, size_t size,
                      const uint8_t* globals, size_t globals_size,
                      int width, int height, bool invert_decode,
                      int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                      const std::atomic<bool>* cancelled) {
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    std::vector<uint8_t> bitmap;
    int stride = 0;
    if (!decode_pdf_jbig2_bitmap(data, size, globals, globals_size, width, height, bitmap, stride)) {
        return false;
    }
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    // JBIG2 native polarity: bit 1 = black (0x00), bit 0 = white (0xFF).
    // If PDF /Decode is [1 0] (invert_decode), flip polarity.
    const bool bit1_is_white = invert_decode;

    if (target_w > 0 && target_h > 0 && (width > target_w || height > target_h)) {
        const double scale = std::min(static_cast<double>(target_w) / width,
                                      static_cast<double>(target_h) / height);
        const int tw = std::max(1, static_cast<int>(std::round(width * scale)));
        const int th = std::max(1, static_cast<int>(std::round(height * scale)));
        rgb_out.assign(static_cast<size_t>(tw) * th * 3, 255);

        std::vector<int> x_to_tx(static_cast<size_t>(width));
        for (int x = 0; x < width; ++x) {
            x_to_tx[x] = std::min(tw - 1, static_cast<int>((static_cast<int64_t>(x) * tw) / width));
        }

        std::vector<uint32_t> accum(static_cast<size_t>(tw), 0);
        std::vector<uint32_t> counts(static_cast<size_t>(tw), 0);
        int cur_ty = 0;
        auto flush_row = [&](int ty) {
            uint8_t* dst = rgb_out.data() + static_cast<size_t>(ty) * tw * 3;
            for (int tx = 0; tx < tw; ++tx) {
                uint8_t g = counts[tx] ? static_cast<uint8_t>((accum[tx] * 255U + counts[tx] / 2U) / counts[tx]) : 255;
                dst[tx * 3 + 0] = g;
                dst[tx * 3 + 1] = g;
                dst[tx * 3 + 2] = g;
            }
            std::fill(accum.begin(), accum.end(), 0);
            std::fill(counts.begin(), counts.end(), 0);
        };

        for (int y = 0; y < height; ++y) {
            if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const int ty = std::min(th - 1, static_cast<int>((static_cast<int64_t>(y) * th) / height));
            if (ty != cur_ty) {
                flush_row(cur_ty);
                cur_ty = ty;
            }
            const uint8_t* src_row = bitmap.data() + static_cast<size_t>(y) * stride;
            for (int x = 0; x < width; ++x) {
                const bool bit = ((src_row[x >> 3] >> (7 - (x & 7))) & 1) != 0;
                const bool is_white = bit1_is_white ? bit : !bit;
                const int tx = x_to_tx[x];
                accum[tx] += is_white ? 1U : 0U;
                counts[tx] += 1U;
            }
        }
        flush_row(cur_ty);
        out_w = tw;
        out_h = th;
        return true;
    }

    if (static_cast<uint64_t>(width) * height > MAX_DECODE_PIXELS) return false;
    rgb_out.resize(static_cast<size_t>(width) * height * 3);
    const uint8_t v_bit1 = bit1_is_white ? 255 : 0;
    const uint8_t v_bit0 = bit1_is_white ? 0 : 255;
    for (int y = 0; y < height; ++y) {
        if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const uint8_t* src_row = bitmap.data() + static_cast<size_t>(y) * stride;
        uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * width * 3;
        for (int x = 0; x < width; ++x) {
            const uint8_t g = (((src_row[x >> 3] >> (7 - (x & 7))) & 1) != 0) ? v_bit1 : v_bit0;
            dst[x * 3 + 0] = g;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = g;
        }
    }
    out_w = width;
    out_h = height;
    return true;
}

bool stream_pdf_jbig2_rows(const uint8_t* data, size_t size,
                           const uint8_t* globals, size_t globals_size,
                           int width, int height, bool invert_decode,
                           const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                           const std::atomic<bool>* cancelled) {
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
    std::vector<uint8_t> bitmap;
    int stride = 0;
    if (!decode_pdf_jbig2_bitmap(data, size, globals, globals_size, width, height, bitmap, stride)) {
        return false;
    }

    const uint8_t v_bit1 = invert_decode ? 255 : 0;
    const uint8_t v_bit0 = invert_decode ? 0 : 255;
    std::vector<uint8_t> rgb_row(static_cast<size_t>(width) * 3);
    for (int y = 0; y < height; ++y) {
        if ((y & 31) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const uint8_t* src_row = bitmap.data() + static_cast<size_t>(y) * stride;
        for (int x = 0; x < width; ++x) {
            const uint8_t g = (((src_row[x >> 3] >> (7 - (x & 7))) & 1) != 0) ? v_bit1 : v_bit0;
            rgb_row[x * 3 + 0] = g;
            rgb_row[x * 3 + 1] = g;
            rgb_row[x * 3 + 2] = g;
        }
        if (!row_cb(y, rgb_row.data())) return false;
    }
    return true;
}
#endif

#ifdef PICEXPLORE_HAVE_OPENJPEG
struct OpjMemStream {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

OPJ_SIZE_T opj_mem_read(void* buf, OPJ_SIZE_T nb_bytes, void* user_data) {
    auto* m = static_cast<OpjMemStream*>(user_data);
    if (m->pos >= m->size) return static_cast<OPJ_SIZE_T>(-1);
    size_t n = std::min<size_t>(static_cast<size_t>(nb_bytes), m->size - m->pos);
    std::memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return static_cast<OPJ_SIZE_T>(n);
}

OPJ_OFF_T opj_mem_skip(OPJ_OFF_T nb_bytes, void* user_data) {
    auto* m = static_cast<OpjMemStream*>(user_data);
    int64_t next = static_cast<int64_t>(m->pos) + static_cast<int64_t>(nb_bytes);
    if (next < 0 || static_cast<size_t>(next) > m->size) return -1;
    m->pos = static_cast<size_t>(next);
    return nb_bytes;
}

OPJ_BOOL opj_mem_seek(OPJ_OFF_T nb_bytes, void* user_data) {
    auto* m = static_cast<OpjMemStream*>(user_data);
    if (nb_bytes < 0 || static_cast<size_t>(nb_bytes) > m->size) return OPJ_FALSE;
    m->pos = static_cast<size_t>(nb_bytes);
    return OPJ_TRUE;
}

bool convert_opj_image_to_rgb(const opj_image_t* img, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    if (!img || img->numcomps < 1) return false;
    const int w = static_cast<int>(img->comps[0].w);
    const int h = static_cast<int>(img->comps[0].h);
    if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * h > MAX_DECODE_PIXELS) return false;

    auto comp_to_u8 = [&](int comp_idx, int x, int y) -> uint8_t {
        const auto& c = img->comps[comp_idx];
        const int cx = (c.dx > 1) ? (x / static_cast<int>(c.dx)) : x;
        const int cy = (c.dy > 1) ? (y / static_cast<int>(c.dy)) : y;
        const int sx = std::clamp(cx, 0, static_cast<int>(c.w) - 1);
        const int sy = std::clamp(cy, 0, static_cast<int>(c.h) - 1);
        int32_t v = c.data[static_cast<size_t>(sy) * c.w + sx];
        if (c.sgnd) v += (1 << (c.prec - 1));
        if (c.prec > 8) v >>= (c.prec - 8);
        else if (c.prec < 8 && c.prec > 0) v = (v * 255) / ((1 << c.prec) - 1);
        return static_cast<uint8_t>(std::clamp(v, 0, 255));
    };

    out_w = w;
    out_h = h;
    rgb_out.resize(static_cast<size_t>(w) * h * 3);

    for (int y = 0; y < h; ++y) {
        uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * w * 3;
        if (img->numcomps == 1) {
            for (int x = 0; x < w; ++x) {
                uint8_t g = comp_to_u8(0, x, y);
                dst[x * 3 + 0] = g;
                dst[x * 3 + 1] = g;
                dst[x * 3 + 2] = g;
            }
        } else if (img->numcomps == 2) {
            for (int x = 0; x < w; ++x) {
                uint8_t g = comp_to_u8(0, x, y);
                uint8_t a = comp_to_u8(1, x, y);
                uint8_t blended = static_cast<uint8_t>((int(g) * a + 255 * (255 - a)) / 255);
                dst[x * 3 + 0] = blended;
                dst[x * 3 + 1] = blended;
                dst[x * 3 + 2] = blended;
            }
        } else if (img->numcomps == 4 && img->color_space == OPJ_CLRSPC_CMYK) {
            for (int x = 0; x < w; ++x) {
                int c = comp_to_u8(0, x, y);
                int m = comp_to_u8(1, x, y);
                int yv = comp_to_u8(2, x, y);
                int k = comp_to_u8(3, x, y);
                dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
            }
        } else {
            const bool has_alpha = (img->numcomps == 4);
            for (int x = 0; x < w; ++x) {
                uint8_t r = comp_to_u8(0, x, y);
                uint8_t g = comp_to_u8(1, x, y);
                uint8_t b = comp_to_u8(2, x, y);
                if (has_alpha) {
                    uint8_t a = comp_to_u8(3, x, y);
                    r = static_cast<uint8_t>((int(r) * a + 255 * (255 - a)) / 255);
                    g = static_cast<uint8_t>((int(g) * a + 255 * (255 - a)) / 255);
                    b = static_cast<uint8_t>((int(b) * a + 255 * (255 - a)) / 255);
                }
                dst[x * 3 + 0] = r;
                dst[x * 3 + 1] = g;
                dst[x * 3 + 2] = b;
            }
        }
    }
    return true;
}

bool stream_pdf_jpx_rows(const uint8_t* data, size_t size,
                         int& out_w, int& out_h,
                         const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                         const std::atomic<bool>* cancelled) {
    if (!data || size < 4) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    const OPJ_CODEC_FORMAT fmt =
        (data[0] == 0xFF && data[1] == 0x4F && data[2] == 0xFF && data[3] == 0x51)
            ? OPJ_CODEC_J2K : OPJ_CODEC_JP2;

    auto open_header = [&](OpjMemStream& mem, opj_stream_t*& stream, opj_codec_t*& codec, opj_image_t*& img) -> bool {
        mem = OpjMemStream{data, size, 0};
        stream = opj_stream_default_create(OPJ_TRUE);
        if (!stream) return false;
        opj_stream_set_user_data(stream, &mem, nullptr);
        opj_stream_set_user_data_length(stream, static_cast<OPJ_UINT64>(size));
        opj_stream_set_read_function(stream, opj_mem_read);
        opj_stream_set_skip_function(stream, opj_mem_skip);
        opj_stream_set_seek_function(stream, opj_mem_seek);
        codec = opj_create_decompress(fmt);
        if (!codec) { opj_stream_destroy(stream); stream = nullptr; return false; }
        opj_dparameters_t params;
        opj_set_default_decoder_parameters(&params);
        if (!opj_setup_decoder(codec, &params) || !opj_read_header(stream, codec, &img) || !img) {
            if (img) { opj_image_destroy(img); img = nullptr; }
            opj_destroy_codec(codec); codec = nullptr;
            opj_stream_destroy(stream); stream = nullptr;
            return false;
        }
        return true;
    };

    OpjMemStream mem{};
    opj_stream_t* stream = nullptr;
    opj_codec_t* codec = nullptr;
    opj_image_t* hdr = nullptr;
    if (!open_header(mem, stream, codec, hdr)) return false;
    const OPJ_INT32 x0 = static_cast<OPJ_INT32>(hdr->x0);
    const OPJ_INT32 y0 = static_cast<OPJ_INT32>(hdr->y0);
    const OPJ_INT32 x1 = static_cast<OPJ_INT32>(hdr->x1);
    const OPJ_INT32 y1 = static_cast<OPJ_INT32>(hdr->y1);
    const int full_w = static_cast<int>(x1 - x0);
    const int full_h = static_cast<int>(y1 - y0);
    opj_image_destroy(hdr);
    opj_destroy_codec(codec);
    opj_stream_destroy(stream);
    if (full_w <= 0 || full_h <= 0) return false;

    out_w = full_w;
    out_h = full_h;

    constexpr int BAND_H = 256;
    std::vector<uint8_t> band_rgb;
    for (int by = 0; by < full_h; by += BAND_H) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const int bh = std::min(BAND_H, full_h - by);

        opj_stream_t* bstream = nullptr;
        opj_codec_t* bcodec = nullptr;
        opj_image_t* bimg = nullptr;
        if (!open_header(mem, bstream, bcodec, bimg)) return false;

        bool ok = opj_set_decode_area(bcodec, bimg, x0, y0 + by, x1, y0 + by + bh) &&
                  opj_decode(bcodec, bstream, bimg) &&
                  opj_end_decompress(bcodec, bstream);
        opj_destroy_codec(bcodec);
        opj_stream_destroy(bstream);

        int bw = 0, bdec_h = 0;
        if (ok) ok = convert_opj_image_to_rgb(bimg, band_rgb, bw, bdec_h) && bw == full_w && bdec_h == bh;
        opj_image_destroy(bimg);
        if (!ok) return false;

        for (int r = 0; r < bh; ++r) {
            if (!row_cb(by + r, band_rgb.data() + static_cast<size_t>(r) * full_w * 3)) return false;
        }
    }
    return true;
}

bool decode_pdf_jpx(const uint8_t* data, size_t size,
                    int target_w, int target_h,
                    std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                    const std::atomic<bool>* cancelled) {
    if (!data || size < 4) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    OPJ_CODEC_FORMAT fmt = OPJ_CODEC_JP2;
    if (data[0] == 0xFF && data[1] == 0x4F && data[2] == 0xFF && data[3] == 0x51) {
        fmt = OPJ_CODEC_J2K;
    }

    auto try_decode = [&](OPJ_UINT32 reduce, bool& need_stream_fallback) -> bool {
        need_stream_fallback = false;
        OpjMemStream mem{data, size, 0};
        opj_stream_t* stream = opj_stream_default_create(OPJ_TRUE);
        if (!stream) return false;
        opj_stream_set_user_data(stream, &mem, nullptr);
        opj_stream_set_user_data_length(stream, static_cast<OPJ_UINT64>(size));
        opj_stream_set_read_function(stream, opj_mem_read);
        opj_stream_set_skip_function(stream, opj_mem_skip);
        opj_stream_set_seek_function(stream, opj_mem_seek);

        opj_codec_t* codec = opj_create_decompress(fmt);
        if (!codec) { opj_stream_destroy(stream); return false; }

        opj_dparameters_t params;
        opj_set_default_decoder_parameters(&params);
        params.cp_reduce = reduce;
        if (!opj_setup_decoder(codec, &params)) {
            opj_destroy_codec(codec);
            opj_stream_destroy(stream);
            return false;
        }

        opj_image_t* img = nullptr;
        if (!opj_read_header(stream, codec, &img) || !img) {
            if (img) opj_image_destroy(img);
            opj_destroy_codec(codec);
            opj_stream_destroy(stream);
            return false;
        }

        // Compute optimal wavelet resolution reduction factor when thumbnailing large JP2s.
        OPJ_UINT32 used_reduce = reduce;
        if (reduce == 0 && target_w > 0 && target_h > 0 && img->numcomps >= 1) {
            const int fw = static_cast<int>(img->comps[0].w);
            const int fh = static_cast<int>(img->comps[0].h);
            OPJ_UINT32 want = 0;
            int rw = fw, rh = fh;
            while (want < 5 && (rw / 2) >= target_w && (rh / 2) >= target_h) {
                rw /= 2; rh /= 2; ++want;
            }
            if (want > 0 && opj_set_decoded_resolution_factor(codec, want)) {
                used_reduce = want;
            }
        }

        if (img->numcomps >= 1) {
            const uint64_t rw = (img->comps[0].w + ((1ULL << used_reduce) - 1)) >> used_reduce;
            const uint64_t rh = (img->comps[0].h + ((1ULL << used_reduce) - 1)) >> used_reduce;
            if (rw * rh > MAX_DECODE_PIXELS) {
                need_stream_fallback = (target_w > 0 && target_h > 0);
                opj_image_destroy(img);
                opj_destroy_codec(codec);
                opj_stream_destroy(stream);
                return false;
            }
        }

        bool ok = opj_decode(codec, stream, img) && opj_end_decompress(codec, stream);
        opj_destroy_codec(codec);
        opj_stream_destroy(stream);
        if (!ok) {
            need_stream_fallback = (target_w > 0 && target_h > 0);
            opj_image_destroy(img);
            return false;
        }
        ok = convert_opj_image_to_rgb(img, rgb_out, out_w, out_h);
        opj_image_destroy(img);
        return ok;
    };

    // Fast path: OpenJPEG native wavelet resolution reduction (cp_reduce / resolution factor).
    bool need_stream = false;
    if (try_decode(0, need_stream)) return true;

    // If a huge >64MP JP2 had insufficient wavelet decomposition levels for cp_reduce,
    // stream 256-row bands and box-average into target_w x target_h with bounded memory!
    if (need_stream && target_w > 0 && target_h > 0) {
        int fw = 0, fh = 0;
        int tw = 0, th = 0;
        std::vector<uint64_t> sums;
        int cur_ty = 0;
        std::vector<uint8_t> scaled_rgb;
        auto flush_row = [&](int ty) {
            if (ty < 0 || ty >= th) return;
            uint8_t* dst = scaled_rgb.data() + static_cast<size_t>(ty) * tw * 3;
            for (int x = 0; x < tw; ++x) {
                const uint64_t* s = sums.data() + static_cast<size_t>(x) * 4;
                const uint64_t c = s[3];
                if (c > 0) {
                    dst[x * 3 + 0] = static_cast<uint8_t>((s[0] + c / 2) / c);
                    dst[x * 3 + 1] = static_cast<uint8_t>((s[1] + c / 2) / c);
                    dst[x * 3 + 2] = static_cast<uint8_t>((s[2] + c / 2) / c);
                }
            }
            std::fill(sums.begin(), sums.end(), 0);
        };
        if (stream_pdf_jpx_rows(data, size, fw, fh, [&](int y, const uint8_t* rgb_row) -> bool {
            if (y == 0) {
                const double sc = std::min({1.0, static_cast<double>(target_w) / fw, static_cast<double>(target_h) / fh});
                tw = std::max(1, static_cast<int>(std::llround(fw * sc)));
                th = std::max(1, static_cast<int>(std::llround(fh * sc)));
                scaled_rgb.assign(static_cast<size_t>(tw) * th * 3, 0);
                sums.assign(static_cast<size_t>(tw) * 4, 0);
                cur_ty = 0;
            }
            const int ty = std::min(th - 1, static_cast<int>((static_cast<int64_t>(y) * th) / fh));
            if (ty != cur_ty) { flush_row(cur_ty); cur_ty = ty; }
            for (int x = 0; x < fw; ++x) {
                const int tx = std::min(tw - 1, static_cast<int>((static_cast<int64_t>(x) * tw) / fw));
                uint64_t* s = sums.data() + static_cast<size_t>(tx) * 4;
                s[0] += rgb_row[static_cast<size_t>(x) * 3 + 0];
                s[1] += rgb_row[static_cast<size_t>(x) * 3 + 1];
                s[2] += rgb_row[static_cast<size_t>(x) * 3 + 2];
                s[3] += 1;
            }
            return true;
        }, cancelled)) {
            flush_row(cur_ty);
            rgb_out = std::move(scaled_rgb);
            out_w = tw;
            out_h = th;
            return true;
        }
    }
    return false;
}
#endif

bool encode_rgb_to_png(const uint8_t* rgb, int w, int h, std::vector<uint8_t>& out) {
    out.clear();
    if (!rgb || w <= 0 || h <= 0) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        out.clear();
        return false;
    }
    auto write_fn = [](png_structp p, png_bytep data, png_size_t len) {
        auto* vec = static_cast<std::vector<uint8_t>*>(png_get_io_ptr(p));
        vec->insert(vec->end(), data, data + len);
    };
    auto flush_fn = [](png_structp) {};
    png_set_write_fn(png, &out, write_fn, flush_fn);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h),
                 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<png_const_bytep> rows(static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        rows[static_cast<size_t>(y)] = rgb + static_cast<size_t>(y) * w * 3;
    }
    png_write_image(png, const_cast<png_bytepp>(rows.data()));
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return !out.empty();
}

std::string format_xxh128_hex(const XXH128_hash_t& h) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0')
        << std::setw(16) << h.high64
        << std::setw(16) << h.low64;
    return oss.str();
}



} // namespace pdf_internal
