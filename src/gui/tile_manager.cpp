#include "tile_manager.h"
#include "../platform.h"
#include "../color_management.h"
#include "../pdf_image_provider.h"
#include "../djvu_image_reader.h"
#include "../archive_image_provider.h"
#include "../raw_preview.h"
#include "utils.h"
#include <png.h>
#include <jpeglib.h>
#include <tiffio.h>
#include <webp/decode.h>
#ifdef PICEXPLORE_HAVE_WEBPDEMUX
#include <webp/demux.h>
#endif
#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif
#include <setjmp.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>

namespace fs = std::filesystem;

namespace {

// Streams full-resolution RGB rows (0..height-1) and builds a complete power-of-2
// mipmap pyramid (z0..max_level) in a single bounded-memory streaming pass.
class StreamingPyramidBuilder {
public:
    StreamingPyramidBuilder(const fs::path& output_dir, int orig_w, int orig_h, int max_level)
        : out_dir_(output_dir), max_level_(max_level) {
        levels_.resize(static_cast<size_t>(max_level_) + 1);
        for (int l = 0; l <= max_level_; ++l) {
            auto& lv = levels_[static_cast<size_t>(l)];
            lv.level = l;
            lv.width = TileManager::level_dim(orig_w, l);
            lv.height = TileManager::level_dim(orig_h, l);
            lv.stripe_rows = std::min(TileManager::TILE_SIZE, lv.height);
            lv.stripe.resize(static_cast<size_t>(lv.width) * lv.stripe_rows * 3);
            if (l < max_level_) {
                lv.prev_row.resize(static_cast<size_t>(lv.width) * 3);
            }
        }
    }

    static uint64_t estimate_memory_bytes(int orig_w, int orig_h, int max_level) {
        uint64_t total = 4ULL * 1024 * 1024;
        for (int l = 0; l <= max_level; ++l) {
            int w = TileManager::level_dim(orig_w, l);
            int h = TileManager::level_dim(orig_h, l);
            int sr = std::min(TileManager::TILE_SIZE, h);
            total += static_cast<uint64_t>(w) * sr * 3;
            total += static_cast<uint64_t>(w) * 3;
        }
        return total;
    }

    bool push_row(const uint8_t* rgb_row) {
        return push_row_level(0, rgb_row);
    }

    bool finish() {
        for (int l = 0; l <= max_level_; ++l) {
            auto& lv = levels_[static_cast<size_t>(l)];
            // Flush any odd trailing row into the next coarser level
            if (l < max_level_ && lv.has_prev_row) {
                std::vector<uint8_t> down(static_cast<size_t>(levels_[static_cast<size_t>(l) + 1].width) * 3);
                downsample_row_pair(lv.prev_row.data(), lv.prev_row.data(), lv.width, down.data());
                lv.has_prev_row = false;
                if (!push_row_level(l + 1, down.data())) return false;
            }
            if (lv.stripe_y > 0) {
                if (!flush_stripe(lv)) return false;
            }
        }
        return true;
    }

private:
    struct LevelState {
        int level = 0;
        int width = 0;
        int height = 0;
        int stripe_rows = 0;
        int stripe_y = 0;
        int tile_y = 0;
        std::vector<uint8_t> stripe;
        std::vector<uint8_t> prev_row;
        bool has_prev_row = false;
    };

    static void downsample_row_pair(const uint8_t* r0, const uint8_t* r1, int src_w, uint8_t* dst) {
        const int dst_w = (src_w + 1) / 2;
        for (int x = 0; x < dst_w; ++x) {
            const int x0 = x * 2;
            const int x1 = std::min(src_w - 1, x0 + 1);
            const size_t o0 = static_cast<size_t>(x0) * 3;
            const size_t o1 = static_cast<size_t>(x1) * 3;
            for (int c = 0; c < 3; ++c) {
                int sum = r0[o0 + c] + r0[o1 + c] + r1[o0 + c] + r1[o1 + c];
                dst[static_cast<size_t>(x) * 3 + c] = static_cast<uint8_t>((sum + 2) >> 2);
            }
        }
    }

    bool push_row_level(int l, const uint8_t* rgb_row) {
        auto& lv = levels_[static_cast<size_t>(l)];
        const size_t row_bytes = static_cast<size_t>(lv.width) * 3;
        std::memcpy(lv.stripe.data() + static_cast<size_t>(lv.stripe_y) * row_bytes, rgb_row, row_bytes);
        ++lv.stripe_y;

        if (l < max_level_) {
            if (!lv.has_prev_row) {
                std::memcpy(lv.prev_row.data(), rgb_row, row_bytes);
                lv.has_prev_row = true;
            } else {
                const int next_w = levels_[static_cast<size_t>(l) + 1].width;
                std::vector<uint8_t> down(static_cast<size_t>(next_w) * 3);
                downsample_row_pair(lv.prev_row.data(), rgb_row, lv.width, down.data());
                lv.has_prev_row = false;
                if (!push_row_level(l + 1, down.data())) return false;
            }
        }

        if (lv.stripe_y >= lv.stripe_rows) {
            if (!flush_stripe(lv)) return false;
        }
        return true;
    }

    bool flush_stripe(LevelState& lv) {
        const int th = lv.stripe_y;
        if (th <= 0) return true;
        const int ts = TileManager::TILE_SIZE;
        const int tiles_x = (lv.width + ts - 1) / ts;
        std::vector<uint8_t> tile_rgb;

        for (int tx = 0; tx < tiles_x; ++tx) {
            const int tw = std::min(ts, lv.width - tx * ts);
            tile_rgb.resize(static_cast<size_t>(tw) * th * 3);
            for (int y = 0; y < th; ++y) {
                const uint8_t* src = lv.stripe.data() + (static_cast<size_t>(y) * lv.width + static_cast<size_t>(tx) * ts) * 3;
                std::memcpy(tile_rgb.data() + static_cast<size_t>(y) * tw * 3, src, static_cast<size_t>(tw) * 3);
            }
            auto encoded = encode_jpeg(tile_rgb.data(), tw, th, 85);
            if (encoded.empty()) return false;

            const fs::path tile_path = out_dir_ /
                ("z" + std::to_string(lv.level) + "_" + std::to_string(tx) + "_" + std::to_string(lv.tile_y) + ".jpg");
            std::ofstream output(tile_path, std::ios::binary | std::ios::trunc);
            output.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
            output.close();
            if (!output) return false;
        }

        lv.stripe_y = 0;
        ++lv.tile_y;
        return true;
    }

    fs::path out_dir_;
    int max_level_ = 0;
    std::vector<LevelState> levels_;
};

struct TileJpegError {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

void tile_jpeg_error_exit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<TileJpegError*>(cinfo->err);
    longjmp(err->setjmp_buffer, 1);
}

bool stream_png_to_pyramid(const std::string& path, StreamingPyramidBuilder& builder,
                           const std::function<bool()>& keep_going,
                           const std::function<void(int, int)>& on_stripe_progress) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) { fclose(file); return false; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, nullptr, nullptr); fclose(file); return false; }

    std::vector<uint8_t> row_buf, icc_profile;
    auto close = [&] { png_destroy_read_struct(&png, &info, nullptr); fclose(file); };
    if (setjmp(png_jmpbuf(png))) { close(); return false; }

    png_init_io(png, file);
    png_read_info(png, info);
#ifdef PICEXPLORE_HAVE_LCMS2
    {
        png_charp icc_name = nullptr;
        int comp_type = 0;
        png_bytep icc_ptr = nullptr;
        png_uint_32 icc_len = 0;
        if (png_get_iCCP(png, info, &icc_name, &comp_type, &icc_ptr, &icc_len) == PNG_INFO_iCCP &&
            icc_ptr && icc_len >= 128 && icc_len <= 16U * 1024U * 1024U) {
            icc_profile.assign(icc_ptr, icc_ptr + icc_len);
        }
    }
#endif
    const int width = static_cast<int>(png_get_image_width(png, info));
    const int height = static_cast<int>(png_get_image_height(png, info));
    if (width <= 0 || height <= 0 || png_get_interlace_type(png, info) != PNG_INTERLACE_NONE) {
        close();
        return false;
    }
    const auto color = png_get_color_type(png, info);
    if (png_get_bit_depth(png, info) == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && png_get_bit_depth(png, info) < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if ((color & PNG_COLOR_MASK_ALPHA) || png_get_valid(png, info, PNG_INFO_tRNS)) png_set_strip_alpha(png);
    png_read_update_info(png, info);
    if (png_get_rowbytes(png, info) != static_cast<size_t>(width) * 3) { close(); return false; }

    row_buf.resize(static_cast<size_t>(width) * 3);
    const int total_stripes = (height + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;
    for (int y = 0; y < height; ++y) {
        if ((y & 63) == 0 && !keep_going()) { close(); return false; }
        png_read_row(png, row_buf.data(), nullptr);
        if (!icc_profile.empty()) {
            apply_icc_profile_to_srgb(icc_profile.data(), icc_profile.size(),
                                      row_buf.data(), static_cast<size_t>(width));
        }
        if (!builder.push_row(row_buf.data())) { close(); return false; }
        if (((y + 1) % TileManager::TILE_SIZE == 0) || y + 1 == height) {
            on_stripe_progress((y / TileManager::TILE_SIZE) + 1, total_stripes);
        }
    }
    png_read_end(png, info);
    close();
    return builder.finish();
}

static void extract_tile_jpeg_icc(const jpeg_decompress_struct& cinfo, std::vector<uint8_t>& icc_out) {
    icc_out.clear();
#ifdef PICEXPLORE_HAVE_LCMS2
    constexpr char kSig[12] = {'I','C','C','_','P','R','O','F','I','L','E','\0'};
    int total_chunks = 0;
    std::vector<std::vector<uint8_t>> chunks;
    for (jpeg_saved_marker_ptr m = cinfo.marker_list; m; m = m->next) {
        if (m->marker != JPEG_APP0 + 2 || m->data_length <= 14) continue;
        if (std::memcmp(m->data, kSig, 12) != 0) continue;
        const int seq = m->data[12];
        const int cnt = m->data[13];
        if (seq < 1 || cnt < 1 || seq > cnt || cnt > 255) continue;
        if (total_chunks == 0) {
            total_chunks = cnt;
            chunks.resize(static_cast<size_t>(cnt));
        } else if (total_chunks != cnt) {
            return;
        }
        chunks[static_cast<size_t>(seq - 1)].assign(m->data + 14, m->data + m->data_length);
    }
    if (total_chunks == 0) return;
    size_t total_len = 0;
    for (const auto& c : chunks) {
        if (c.empty()) return;
        total_len += c.size();
        if (total_len > 16ULL * 1024 * 1024) return;
    }
    icc_out.reserve(total_len);
    for (const auto& c : chunks) icc_out.insert(icc_out.end(), c.begin(), c.end());
#else
    (void)cinfo;
#endif
}

bool stream_jpeg_source_to_pyramid(FILE* infile, const uint8_t* mem_data, size_t mem_size,
                                   StreamingPyramidBuilder& builder,
                                   const std::function<bool()>& keep_going,
                                   const std::function<void(int, int)>& on_stripe_progress) {
    jpeg_decompress_struct cinfo{};
    TileJpegError jerr{};
    std::vector<uint8_t> raw_row, rgb_row, icc_profile;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = tile_jpeg_error_exit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    if (infile) jpeg_stdio_src(&cinfo, infile);
    else jpeg_mem_src(&cinfo, mem_data, mem_size);
#ifdef PICEXPLORE_HAVE_LCMS2
    jpeg_save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);
#endif
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    extract_tile_jpeg_icc(cinfo, icc_profile);

    const bool is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    const bool adobe_cmyk = (cinfo.saw_Adobe_marker != 0 || cinfo.jpeg_color_space == JCS_YCCK);
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;
    jpeg_start_decompress(&cinfo);

    const int width = static_cast<int>(cinfo.output_width);
    const int height = static_cast<int>(cinfo.output_height);
    const int channels = cinfo.output_components;
    if (width <= 0 || height <= 0 || (channels != 1 && channels != 3 && channels != 4)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    raw_row.resize(static_cast<size_t>(width) * channels);
    rgb_row.resize(static_cast<size_t>(width) * 3);
    const int total_stripes = (height + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;

    while (cinfo.output_scanline < cinfo.output_height) {
        const int y = static_cast<int>(cinfo.output_scanline);
        if ((y & 63) == 0 && !keep_going()) {
            jpeg_destroy_decompress(&cinfo);
            return false;
        }
        unsigned char* ptr = raw_row.data();
        jpeg_read_scanlines(&cinfo, &ptr, 1);

        uint8_t* out_ptr = raw_row.data();
        if (is_cmyk && channels == 4) {
            const bool icc_done = !icc_profile.empty() &&
                apply_cmyk_icc_profile_to_srgb(icc_profile.data(), icc_profile.size(),
                                               raw_row.data(), rgb_row.data(),
                                               static_cast<size_t>(width), adobe_cmyk);
            if (!icc_done) {
                for (int x = 0; x < width; ++x) {
                    uint8_t c = raw_row[static_cast<size_t>(x) * 4 + 0];
                    uint8_t m = raw_row[static_cast<size_t>(x) * 4 + 1];
                    uint8_t yv = raw_row[static_cast<size_t>(x) * 4 + 2];
                    uint8_t k = raw_row[static_cast<size_t>(x) * 4 + 3];
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = static_cast<uint8_t>((c * k) / 255);
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = static_cast<uint8_t>((m * k) / 255);
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = static_cast<uint8_t>((yv * k) / 255);
                }
            }
            out_ptr = rgb_row.data();
        } else {
            if (channels == 1) {
                for (int x = 0; x < width; ++x) {
                    uint8_t g = raw_row[static_cast<size_t>(x)];
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = g;
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = g;
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = g;
                }
                out_ptr = rgb_row.data();
            } else if (channels == 4) {
                for (int x = 0; x < width; ++x) {
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = raw_row[static_cast<size_t>(x) * 4 + 0];
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = raw_row[static_cast<size_t>(x) * 4 + 1];
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = raw_row[static_cast<size_t>(x) * 4 + 2];
                }
                out_ptr = rgb_row.data();
            }
            if (!icc_profile.empty()) {
                apply_icc_profile_to_srgb(icc_profile.data(), icc_profile.size(),
                                          out_ptr, static_cast<size_t>(width));
            }
        }

        if (!builder.push_row(out_ptr)) {
            jpeg_destroy_decompress(&cinfo);
            return false;
        }
        if (((y + 1) % TileManager::TILE_SIZE == 0) || y + 1 == height) {
            on_stripe_progress((y / TileManager::TILE_SIZE) + 1, total_stripes);
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return builder.finish();
}

bool stream_jpeg_to_pyramid(const std::string& path, int orientation, StreamingPyramidBuilder& builder,
                            const std::function<bool()>& keep_going,
                            const std::function<void(int, int)>& on_stripe_progress,
                            const std::atomic<bool>* stop_flag) {
    // Non-trivial EXIF rotations/flips: decode and orient in memory when within decode limits.
    if (orientation > 1) {
        auto decoded = decode_image(path, 0, 0, stop_flag);
        if (!decoded) return false;
        const int total_stripes = (decoded.height + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;
        for (int y = 0; y < decoded.height; ++y) {
            if ((y & 63) == 0 && !keep_going()) return false;
            const uint8_t* row = decoded.rgb.data() + static_cast<size_t>(y) * decoded.width * 3;
            if (!builder.push_row(row)) return false;
            if (((y + 1) % TileManager::TILE_SIZE == 0) || y + 1 == decoded.height) {
                on_stripe_progress((y / TileManager::TILE_SIZE) + 1, total_stripes);
            }
        }
        return builder.finish();
    }

    FILE* infile = fopen(path.c_str(), "rb");
    if (!infile) return false;
    const bool ok = stream_jpeg_source_to_pyramid(infile, nullptr, 0, builder, keep_going, on_stripe_progress);
    fclose(infile);
    return ok;
}

bool stream_raw_to_pyramid(const std::string& path, int orientation, StreamingPyramidBuilder& builder,
                           const std::function<bool()>& keep_going,
                           const std::function<void(int, int)>& on_stripe_progress,
                           const std::atomic<bool>* stop_flag) {
    if (orientation > 1) {
        auto decoded = decode_image(path, 0, 0, stop_flag);
        if (!decoded) return false;
        const int total_stripes = (decoded.height + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;
        for (int y = 0; y < decoded.height; ++y) {
            if ((y & 63) == 0 && !keep_going()) return false;
            const uint8_t* row = decoded.rgb.data() + static_cast<size_t>(y) * decoded.width * 3;
            if (!builder.push_row(row)) return false;
            if (((y + 1) % TileManager::TILE_SIZE == 0) || y + 1 == decoded.height) {
                on_stripe_progress((y / TileManager::TILE_SIZE) + 1, total_stripes);
            }
        }
        return builder.finish();
    }
    std::vector<uint8_t> jpg;
    int raw_orient = 1;
    if (!extract_raw_jpeg_preview_file(path, jpg, raw_orient) || jpg.empty()) return false;
    return stream_jpeg_source_to_pyramid(nullptr, jpg.data(), jpg.size(), builder, keep_going, on_stripe_progress);
}

bool stream_tiff_to_pyramid(const std::string& path, StreamingPyramidBuilder& builder,
                            const std::function<bool()>& keep_going,
                            const std::function<void(int, int)>& on_stripe_progress,
                            int page_1based = 1) {
    TIFF* tif = TIFFOpen(path.c_str(), "r");
    if (!tif) return false;
    if (page_1based > 1) {
        int logical = 0, guard = 0;
        bool found_pg = false;
        do {
            uint32_t subfiletype = 0;
            TIFFGetFieldDefaulted(tif, TIFFTAG_SUBFILETYPE, &subfiletype);
            if ((subfiletype & FILETYPE_REDUCEDIMAGE) == 0 || logical == 0) {
                ++logical;
                if (logical == page_1based) { found_pg = true; break; }
            }
            if (++guard > 10000) break;
        } while (TIFFReadDirectory(tif));
        if (!found_pg) {
            TIFFClose(tif);
            return false;
        }
    }

    uint32_t w = 0, h = 0;
    TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w);
    TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h);
    std::vector<uint8_t> icc_profile;
#ifdef PICEXPLORE_HAVE_LCMS2
    {
        uint32_t icc_len = 0;
        void* icc_ptr = nullptr;
        if (TIFFGetField(tif, TIFFTAG_ICCPROFILE, &icc_len, &icc_ptr) && icc_ptr &&
            icc_len >= 128 && icc_len <= 16U * 1024U * 1024U) {
            const auto* p = static_cast<const uint8_t*>(icc_ptr);
            icc_profile.assign(p, p + icc_len);
        }
    }
#endif
    if (w == 0 || h == 0) {
        TIFFClose(tif);
        return false;
    }

    const int width = static_cast<int>(w);
    const int height = static_cast<int>(h);
    const int total_stripes = (height + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;

    // Path A: Tiled TIFF — stream one horizontal band of TIFF tiles at a time using TIFFReadRGBATile
    if (TIFFIsTiled(tif)) {
        uint32_t tw = 0, th = 0;
        TIFFGetField(tif, TIFFTAG_TILEWIDTH, &tw);
        TIFFGetField(tif, TIFFTAG_TILELENGTH, &th);
        if (tw == 0 || th == 0 || uint64_t(tw) * th > 16000000ULL) {
            TIFFClose(tif);
            return false;
        }
        std::vector<uint32_t> tile_rgba(static_cast<size_t>(tw) * th);
        std::vector<uint8_t> band_rgb(static_cast<size_t>(width) * th * 3);

        for (uint32_t y0 = 0; y0 < h; y0 += th) {
            if (!keep_going()) { TIFFClose(tif); return false; }
            const uint32_t band_h = std::min(th, h - y0);
            for (uint32_t x0 = 0; x0 < w; x0 += tw) {
                if (!TIFFReadRGBATile(tif, x0, y0, tile_rgba.data())) {
                    TIFFClose(tif);
                    return false;
                }
                const uint32_t copy_w = std::min(tw, w - x0);
                // TIFFReadRGBATile returns rows bottom-to-top within the tile (row 0 is bottom).
                for (uint32_t r = 0; r < band_h; ++r) {
                    const uint32_t src_r = th - 1 - r;
                    uint8_t* dst = band_rgb.data() + (static_cast<size_t>(r) * width + x0) * 3;
                    const uint32_t* src = tile_rgba.data() + static_cast<size_t>(src_r) * tw;
                    for (uint32_t c = 0; c < copy_w; ++c) {
                        uint32_t px = src[c];
                        dst[c * 3 + 0] = static_cast<uint8_t>(TIFFGetR(px));
                        dst[c * 3 + 1] = static_cast<uint8_t>(TIFFGetG(px));
                        dst[c * 3 + 2] = static_cast<uint8_t>(TIFFGetB(px));
                    }
                }
            }
            for (uint32_t r = 0; r < band_h; ++r) {
                int y = static_cast<int>(y0 + r);
                uint8_t* rptr = band_rgb.data() + static_cast<size_t>(r) * width * 3;
                if (!icc_profile.empty()) {
                    apply_icc_profile_to_srgb(icc_profile.data(), icc_profile.size(),
                                              rptr, static_cast<size_t>(width));
                }
                if (!builder.push_row(rptr)) {
                    TIFFClose(tif);
                    return false;
                }
                if (((y + 1) % TileManager::TILE_SIZE == 0) || y + 1 == height) {
                    on_stripe_progress((y / TileManager::TILE_SIZE) + 1, total_stripes);
                }
            }
        }
        TIFFClose(tif);
        return builder.finish();
    }

    // Path B: Strip-based TIFF — stream one strip at a time via TIFFReadRGBAStrip
    uint32_t rows_per_strip = h;
    TIFFGetFieldDefaulted(tif, TIFFTAG_ROWSPERSTRIP, &rows_per_strip);
    if (rows_per_strip == 0 || rows_per_strip > h) rows_per_strip = h;

    uint16_t orientation = ORIENTATION_TOPLEFT;
    TIFFGetFieldDefaulted(tif, TIFFTAG_ORIENTATION, &orientation);

    if (orientation == ORIENTATION_TOPLEFT && uint64_t(w) * rows_per_strip <= 32000000ULL) {
        std::vector<uint32_t> strip_rgba(static_cast<size_t>(w) * rows_per_strip);
        std::vector<uint8_t> rgb_row(static_cast<size_t>(width) * 3);
        bool ok = true;
        for (uint32_t y0 = 0; y0 < h && ok; y0 += rows_per_strip) {
            if (!keep_going()) { TIFFClose(tif); return false; }
            const uint32_t strip_h = std::min(rows_per_strip, h - y0);
            if (!TIFFReadRGBAStrip(tif, y0, strip_rgba.data())) {
                ok = false;
                break;
            }
            // TIFFReadRGBAStrip returns rows bottom-to-top within the actual strip height.
            for (uint32_t r = 0; r < strip_h; ++r) {
                const uint32_t src_r = strip_h - 1 - r;
                const uint32_t* src = strip_rgba.data() + static_cast<size_t>(src_r) * w;
                for (int c = 0; c < width; ++c) {
                    uint32_t px = src[c];
                    rgb_row[static_cast<size_t>(c) * 3 + 0] = static_cast<uint8_t>(TIFFGetR(px));
                    rgb_row[static_cast<size_t>(c) * 3 + 1] = static_cast<uint8_t>(TIFFGetG(px));
                    rgb_row[static_cast<size_t>(c) * 3 + 2] = static_cast<uint8_t>(TIFFGetB(px));
                }
                int y = static_cast<int>(y0 + r);
                if (!icc_profile.empty()) {
                    apply_icc_profile_to_srgb(icc_profile.data(), icc_profile.size(),
                                              rgb_row.data(), static_cast<size_t>(width));
                }
                if (!builder.push_row(rgb_row.data())) { TIFFClose(tif); return false; }
                if (((y + 1) % TileManager::TILE_SIZE == 0) || y + 1 == height) {
                    on_stripe_progress((y / TileManager::TILE_SIZE) + 1, total_stripes);
                }
            }
        }
        TIFFClose(tif);
        if (ok) return builder.finish();
    } else {
        TIFFClose(tif);
    }

    // Fallback for float / non-standard oriented TIFFs within decode limits
    std::vector<uint8_t> full_rgb;
    int out_w = 0, out_h = 0;
    if (!load_tiff_file(path, 0, 0, full_rgb, out_w, out_h, nullptr, nullptr, nullptr, page_1based) ||
        out_w != width || out_h != height) {
        return false;
    }
    for (int y = 0; y < height; ++y) {
        if ((y & 63) == 0 && !keep_going()) return false;
        if (!builder.push_row(full_rgb.data() + static_cast<size_t>(y) * width * 3)) return false;
        if (((y + 1) % TileManager::TILE_SIZE == 0) || y + 1 == height) {
            on_stripe_progress((y / TileManager::TILE_SIZE) + 1, total_stripes);
        }
    }
    return builder.finish();
}

bool stream_webp_to_pyramid(const std::string& path,
                            StreamingPyramidBuilder& builder,
                            const std::function<bool()>& keep_going,
                            const std::function<void(int, int)>& on_progress) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return false;
    const std::streampos end_pos = file.tellg();
    if (end_pos <= 12 || static_cast<uint64_t>(end_pos) > 128ULL * 1024 * 1024) return false;
    std::vector<uint8_t> data(static_cast<size_t>(end_pos));
    file.seekg(0, std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return false;

    int w = 0, h = 0;
    if (!WebPGetInfo(data.data(), data.size(), &w, &h) || w <= 0 || h <= 0) return false;

    std::vector<uint8_t> icc_profile;
#if defined(PICEXPLORE_HAVE_WEBPDEMUX) && defined(PICEXPLORE_HAVE_LCMS2)
    if (data.size() >= 21 && std::memcmp(data.data() + 12, "VP8X", 4) == 0 && (data[20] & 0x20) != 0) {
        WebPData wp_data{data.data(), data.size()};
        if (WebPDemuxer* dm = WebPDemux(&wp_data)) {
            WebPChunkIterator icc_it{};
            if (WebPDemuxGetChunk(dm, "ICCP", 1, &icc_it) && icc_it.chunk.bytes && icc_it.chunk.size >= 128) {
                icc_profile.assign(icc_it.chunk.bytes, icc_it.chunk.bytes + icc_it.chunk.size);
            }
            WebPDemuxReleaseChunkIterator(&icc_it);
            WebPDemuxDelete(dm);
        }
    }
#endif

    const int total_stripes = (h + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;
    std::vector<uint8_t> band(static_cast<size_t>(w) * TileManager::TILE_SIZE * 3);

    for (int y0 = 0; y0 < h; y0 += TileManager::TILE_SIZE) {
        if (!keep_going()) return false;
        const int bh = std::min(TileManager::TILE_SIZE, h - y0);
        WebPDecoderConfig config;
        if (!WebPInitDecoderConfig(&config)) return false;
        config.options.use_cropping = 1;
        config.options.crop_left = 0;
        config.options.crop_top = y0;
        config.options.crop_width = w;
        config.options.crop_height = bh;
        config.output.colorspace = MODE_RGB;
        config.output.u.RGBA.rgba = band.data();
        config.output.u.RGBA.stride = w * 3;
        config.output.u.RGBA.size = static_cast<size_t>(w) * bh * 3;
        config.output.is_external_memory = 1;

        if (WebPDecode(data.data(), data.size(), &config) != VP8_STATUS_OK) return false;
        if (!icc_profile.empty()) {
            apply_icc_profile_to_srgb(icc_profile.data(), icc_profile.size(),
                                      band.data(), static_cast<size_t>(w) * bh);
        }
        for (int r = 0; r < bh; ++r) {
            if (!builder.push_row(band.data() + static_cast<size_t>(r) * w * 3)) return false;
        }
        on_progress((y0 / TileManager::TILE_SIZE) + 1, total_stripes);
    }
    return builder.finish();
}

bool stream_bmp_to_pyramid(const std::string& path,
                           StreamingPyramidBuilder& builder,
                           const std::function<bool()>& keep_going,
                           const std::function<void(int, int)>& on_progress) {
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) return false;
    platform::advise_sequential_read(fp);
    uint8_t h[54];
    if (fread(h, 1, sizeof(h), fp) != sizeof(h) || h[0] != 'B' || h[1] != 'M') {
        fclose(fp);
        return false;
    }
    auto rd16 = [&](size_t o) -> uint16_t { return static_cast<uint16_t>(h[o]) | (static_cast<uint16_t>(h[o + 1]) << 8); };
    auto rd32 = [&](size_t o) -> uint32_t {
        return static_cast<uint32_t>(h[o]) | (static_cast<uint32_t>(h[o + 1]) << 8) |
               (static_cast<uint32_t>(h[o + 2]) << 16) | (static_cast<uint32_t>(h[o + 3]) << 24);
    };
    const uint32_t data_off = rd32(10);
    const uint32_t dib_sz = rd32(14);
    const int32_t bw = static_cast<int32_t>(rd32(18));
    const int32_t bh = static_cast<int32_t>(rd32(22));
    const uint16_t planes = rd16(26);
    const uint16_t bpp = rd16(28);
    const uint32_t comp = rd32(30);
    if (dib_sz < 40 || data_off < 54 || bw <= 0 || bh == 0 || bh == INT32_MIN ||
        planes != 1 || comp != 0 || (bpp != 24 && bpp != 32)) {
        fclose(fp);
        return false;
    }
    const int abs_h = std::abs(bh);
    const bool top_down = (bh < 0);
    const int step = bpp / 8;
    const size_t row_stride = ((static_cast<size_t>(bw) * step) + 3u) & ~size_t(3);
    const int total_stripes = (abs_h + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;

    std::vector<uint8_t> raw_row(row_stride);
    std::vector<uint8_t> rgb_row(static_cast<size_t>(bw) * 3);

    for (int y = 0; y < abs_h; ++y) {
        if ((y & 31) == 0 && !keep_going()) { fclose(fp); return false; }
        const int file_row = top_down ? y : (abs_h - 1 - y);
        const off_t row_off = static_cast<off_t>(data_off) + static_cast<off_t>(file_row) * static_cast<off_t>(row_stride);
        if (fseeko(fp, row_off, SEEK_SET) != 0 || fread(raw_row.data(), 1, row_stride, fp) != row_stride) {
            fclose(fp);
            return false;
        }
        for (int x = 0; x < bw; ++x) {
            const uint8_t* p = raw_row.data() + static_cast<size_t>(x) * step;
            rgb_row[static_cast<size_t>(x) * 3 + 0] = p[2];
            rgb_row[static_cast<size_t>(x) * 3 + 1] = p[1];
            rgb_row[static_cast<size_t>(x) * 3 + 2] = p[0];
        }
        if (!builder.push_row(rgb_row.data())) { fclose(fp); return false; }
        if (((y + 1) % TileManager::TILE_SIZE) == 0 || y + 1 == abs_h) {
            on_progress((y + 1 + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE, total_stripes);
        }
    }
    fclose(fp);
    return builder.finish();
}

#ifdef PICEXPLORE_HAVE_OPENJPEG
bool stream_jp2_to_pyramid(const std::string& path,
                           StreamingPyramidBuilder& builder,
                           const std::function<bool()>& keep_going,
                           const std::function<void(int, int)>& on_progress) {
    uint8_t sig[12]{};
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        f.read(reinterpret_cast<char*>(sig), sizeof(sig));
        if (f.gcount() < 4) return false;
    }
    static constexpr uint8_t JP2_SIG[12] = {0x00,0x00,0x00,0x0C,0x6A,0x50,0x20,0x20,0x0D,0x0A,0x87,0x0A};
    OPJ_CODEC_FORMAT fmt = OPJ_CODEC_JP2;
    if (std::memcmp(sig, JP2_SIG, 12) == 0) fmt = OPJ_CODEC_JP2;
    else if (sig[0] == 0xFF && sig[1] == 0x4F && sig[2] == 0xFF && sig[3] == 0x51) fmt = OPJ_CODEC_J2K;
    else return false;

    auto open_hdr = [&](opj_stream_t*& st, opj_codec_t*& codec, opj_image_t*& img) -> bool {
        st = opj_stream_create_default_file_stream(path.c_str(), OPJ_TRUE);
        if (!st) return false;
        codec = opj_create_decompress(fmt);
        if (!codec) { opj_stream_destroy(st); st = nullptr; return false; }
        opj_set_info_handler(codec, nullptr, nullptr);
        opj_set_warning_handler(codec, nullptr, nullptr);
        opj_set_error_handler(codec, nullptr, nullptr);
        opj_dparameters_t params;
        opj_set_default_decoder_parameters(&params);
        if (!opj_setup_decoder(codec, &params) || !opj_read_header(st, codec, &img) || !img || img->numcomps < 1) {
            if (img) { opj_image_destroy(img); img = nullptr; }
            opj_destroy_codec(codec); codec = nullptr;
            opj_stream_destroy(st); st = nullptr;
            return false;
        }
        return true;
    };

    opj_stream_t* st = nullptr;
    opj_codec_t* codec = nullptr;
    opj_image_t* hdr = nullptr;
    if (!open_hdr(st, codec, hdr)) return false;
    const OPJ_INT32 x0 = static_cast<OPJ_INT32>(hdr->x0);
    const OPJ_INT32 y0 = static_cast<OPJ_INT32>(hdr->y0);
    const OPJ_INT32 x1 = static_cast<OPJ_INT32>(hdr->x1);
    const OPJ_INT32 y1 = static_cast<OPJ_INT32>(hdr->y1);
    const int full_w = static_cast<int>(x1 - x0);
    const int full_h = static_cast<int>(y1 - y0);
    opj_image_destroy(hdr);
    opj_destroy_codec(codec);
    opj_stream_destroy(st);
    if (full_w <= 0 || full_h <= 0) return false;

    const int total_stripes = (full_h + TileManager::TILE_SIZE - 1) / TileManager::TILE_SIZE;
    std::vector<uint8_t> rgb_row(static_cast<size_t>(full_w) * 3);

    for (int by = 0; by < full_h; by += TileManager::TILE_SIZE) {
        if (!keep_going()) return false;
        const int bh = std::min(TileManager::TILE_SIZE, full_h - by);
        opj_stream_t* bst = nullptr;
        opj_codec_t* bc = nullptr;
        opj_image_t* bi = nullptr;
        if (!open_hdr(bst, bc, bi)) return false;
        const bool ok = opj_set_decode_area(bc, bi, x0, y0 + by, x1, y0 + by + bh) &&
                        opj_decode(bc, bst, bi) && opj_end_decompress(bc, bst);
        opj_destroy_codec(bc);
        opj_stream_destroy(bst);
        if (!ok || !bi || bi->numcomps < 1 ||
            static_cast<int>(bi->comps[0].w) != full_w || static_cast<int>(bi->comps[0].h) != bh) {
            if (bi) opj_image_destroy(bi);
            return false;
        }

        auto comp_u8 = [&](int comp_idx, int x, int y) -> uint8_t {
            const auto& c = bi->comps[comp_idx];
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

        for (int r = 0; r < bh; ++r) {
            if (bi->numcomps == 1) {
                for (int x = 0; x < full_w; ++x) {
                    uint8_t g = comp_u8(0, x, r);
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = g;
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = g;
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = g;
                }
            } else if (bi->numcomps == 2) {
                for (int x = 0; x < full_w; ++x) {
                    uint8_t g = comp_u8(0, x, r), a = comp_u8(1, x, r);
                    uint8_t bl = static_cast<uint8_t>((int(g) * a + 255 * (255 - a)) / 255);
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = bl;
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = bl;
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = bl;
                }
            } else if (bi->numcomps == 4 && bi->color_space == OPJ_CLRSPC_CMYK) {
                for (int x = 0; x < full_w; ++x) {
                    int c = comp_u8(0, x, r), m = comp_u8(1, x, r), yv = comp_u8(2, x, r), k = comp_u8(3, x, r);
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
                }
            } else {
                const bool has_alpha = (bi->numcomps == 4);
                for (int x = 0; x < full_w; ++x) {
                    uint8_t R = comp_u8(0, x, r), G = comp_u8(1, x, r), B = comp_u8(2, x, r);
                    if (has_alpha) {
                        uint8_t a = comp_u8(3, x, r);
                        R = static_cast<uint8_t>((int(R) * a + 255 * (255 - a)) / 255);
                        G = static_cast<uint8_t>((int(G) * a + 255 * (255 - a)) / 255);
                        B = static_cast<uint8_t>((int(B) * a + 255 * (255 - a)) / 255);
                    }
                    rgb_row[static_cast<size_t>(x) * 3 + 0] = R;
                    rgb_row[static_cast<size_t>(x) * 3 + 1] = G;
                    rgb_row[static_cast<size_t>(x) * 3 + 2] = B;
                }
            }
            if (!builder.push_row(rgb_row.data())) {
                opj_image_destroy(bi);
                return false;
            }
        }
        opj_image_destroy(bi);
        on_progress((by / TileManager::TILE_SIZE) + 1, total_stripes);
    }
    return builder.finish();
}
#endif

} // namespace

TileManager::TileManager(moodycamel::ConcurrentQueue<UpdateEvent>& queue, uint64_t session)
    : publisher_(queue, session, &stop_) {
#if defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0) {
        uint64_t total_ram = static_cast<uint64_t>(pages) * static_cast<uint64_t>(page_size);
        // With a multi-resolution mipmap pyramid, only ~15-30 tiles are visible at any zoom level.
        // 384-512 MB comfortably holds >512 tiles across all LOD levels without 1.25 GB bloat.
        if (total_ram >= 8ULL * 1024 * 1024 * 1024) {
            max_cache_bytes_ = 512ULL * 1024 * 1024;
            max_pending_reads_ = 1024;
        } else {
            max_cache_bytes_ = 384ULL * 1024 * 1024;
            max_pending_reads_ = 768;
        }
    }
#endif
    generator_ = std::thread(&TileManager::generate_worker, this);
    const int num_readers = std::min<int>(2, static_cast<int>(WorkPermit::limit()));
    for (int i = 0; i < num_readers; ++i) {
        readers_.emplace_back(&TileManager::read_worker, this);
    }
}

TileManager::~TileManager() {
    stop_ = true;
    cancel();
    if (generator_.joinable()) generator_.join();
    for (auto& r : readers_) {
        if (r.joinable()) r.join();
    }
}

void TileManager::init(const std::string& cache_dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_dir_ = cache_dir + "/tiles";
}

void TileManager::set_disk_cache_quota_bytes(uint64_t max_bytes) {
    disk_cache_quota_bytes_.store(max_bytes, std::memory_order_relaxed);
}

uint64_t TileManager::disk_cache_quota_bytes() const {
    return disk_cache_quota_bytes_.load(std::memory_order_relaxed);
}

TileManager::TileDiskCacheStats TileManager::inspect_disk_cache(const std::string& tiles_dir) {
    TileDiskCacheStats stats;
    if (tiles_dir.empty()) return stats;
    std::error_code ec;
    if (!fs::exists(tiles_dir, ec) || !fs::is_directory(tiles_dir, ec)) return stats;

    for (const auto& entry : fs::directory_iterator(tiles_dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code entry_ec;
        if (entry.is_directory(entry_ec) && !entry_ec) {
            if (fs::is_regular_file(entry.path() / "v3" / "ready.marker", entry_ec) && !entry_ec) {
                ++stats.pyramid_count;
            }
            for (const auto& sub : fs::recursive_directory_iterator(
                     entry.path(), fs::directory_options::skip_permission_denied, entry_ec)) {
                if (entry_ec) { entry_ec.clear(); continue; }
                std::error_code f_ec;
                if (sub.is_regular_file(f_ec) && !f_ec) {
                    ++stats.file_count;
                    auto sz = sub.file_size(f_ec);
                    if (!f_ec) stats.total_bytes += sz;
                }
            }
        } else if (entry.is_regular_file(entry_ec) && !entry_ec) {
            ++stats.file_count;
            auto sz = entry.file_size(entry_ec);
            if (!entry_ec) stats.total_bytes += sz;
        }
    }
    return stats;
}

uint64_t TileManager::enforce_disk_cache_quota(const std::string& tiles_dir,
                                               uint64_t max_bytes,
                                               const std::string& keep_hash) {
    if (max_bytes == 0 || tiles_dir.empty()) return 0;
    std::error_code ec;
    if (!fs::exists(tiles_dir, ec) || !fs::is_directory(tiles_dir, ec)) return 0;

    struct PyramidEntry {
        fs::path path;
        std::string name;
        uint64_t bytes = 0;
        fs::file_time_type last_used{};
    };

    std::vector<PyramidEntry> entries;
    uint64_t total_bytes = 0;

    for (const auto& entry : fs::directory_iterator(tiles_dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code item_ec;
        if (!entry.is_directory(item_ec) || item_ec) continue;

        PyramidEntry pe;
        pe.path = entry.path();
        pe.name = entry.path().filename().string();

        const fs::path marker = pe.path / "v3" / "ready.marker";
        std::error_code t_ec;
        if (fs::is_regular_file(marker, t_ec) && !t_ec) {
            pe.last_used = fs::last_write_time(marker, t_ec);
        } else {
            t_ec.clear();
            pe.last_used = fs::last_write_time(pe.path, t_ec);
        }

        std::error_code walk_ec;
        for (const auto& sub : fs::recursive_directory_iterator(
                 pe.path, fs::directory_options::skip_permission_denied, walk_ec)) {
            if (walk_ec) { walk_ec.clear(); continue; }
            std::error_code f_ec;
            if (sub.is_regular_file(f_ec) && !f_ec) {
                auto sz = sub.file_size(f_ec);
                if (!f_ec) pe.bytes += sz;
            }
        }
        total_bytes += pe.bytes;
        entries.push_back(std::move(pe));
    }

    if (total_bytes <= max_bytes) return 0;

    std::sort(entries.begin(), entries.end(), [](const PyramidEntry& a, const PyramidEntry& b) {
        if (a.last_used != b.last_used) return a.last_used < b.last_used;
        return a.name < b.name;
    });

    uint64_t freed = 0;
    for (const auto& pe : entries) {
        if (total_bytes <= max_bytes) break;
        if (!keep_hash.empty() && pe.name == keep_hash) continue;
        std::error_code rm_ec;
        fs::remove_all(pe.path, rm_ec);
        if (!rm_ec) {
            total_bytes = (pe.bytes < total_bytes) ? (total_bytes - pe.bytes) : 0;
            freed += pe.bytes;
        }
    }
    return freed;
}

uint64_t TileManager::clear_disk_cache(const std::string& tiles_dir) {
    if (tiles_dir.empty()) return 0;
    const auto stats = inspect_disk_cache(tiles_dir);
    std::error_code ec;
    if (!fs::exists(tiles_dir, ec) || !fs::is_directory(tiles_dir, ec)) return 0;

    for (const auto& entry : fs::directory_iterator(tiles_dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code rm_ec;
        fs::remove_all(entry.path(), rm_ec);
    }
    return stats.total_bytes;
}

uint64_t TileManager::clear_all_tiles() {
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++sequence_;
        pending_ = false;
        reads_.clear();
        pending_reads_.clear();
        failed_reads_.clear();
        ready_.clear();
        cache_.clear();
        cache_map_.clear();
        cache_bytes_ = 0;
        dir = cache_dir_;
        wake_.notify_all();
    }
    return clear_disk_cache(dir);
}

void TileManager::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++sequence_;
    pending_ = false;
    reads_.clear();
    pending_reads_.clear();
    failed_reads_.clear();
    wake_.notify_all();
}

bool TileManager::current(const Request& req) const {
    return !stop_ && req.sequence == sequence_;
}

void TileManager::request_tiles(size_t id, const std::string& path, const std::string& hash,
                                uint64_t revision, uint64_t request) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++sequence_;
    active_ = {{publisher_.session(), id, revision, request}, path, hash, sequence_.load()};
    reads_.clear();
    pending_reads_.clear();
    failed_reads_.clear();
    pending_ = true;
    wake_.notify_all();
}

bool TileManager::are_tiles_ready(const std::string& hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_.count(hash) != 0;
}

int TileManager::max_zoom_level(const std::string& hash) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = ready_.find(hash);
    return (it != ready_.end()) ? it->second.max_level : 0;
}

std::shared_ptr<const TileManager::Tile> TileManager::get_cached_tile_only(
    const std::string& hash, int tx, int ty, int zoom) {
    if (tx < 0 || ty < 0 || zoom < 0 || zoom >= MAX_PYRAMID_LEVELS) return {};
    const std::string name = "z" + std::to_string(zoom) + "_" + std::to_string(tx) + "_" + std::to_string(ty) + ".jpg";
    const std::string key = hash + "/" + name;
    std::lock_guard<std::mutex> lock(mutex_);
    auto cached = cache_map_.find(key);
    if (cached != cache_map_.end()) {
        cache_.splice(cache_.begin(), cache_, cached->second);
        return cached->second->tile;
    }
    return {};
}

std::shared_ptr<const TileManager::Tile> TileManager::get_tile(
    const std::string& hash, int tx, int ty, int zoom) {
    if (tx < 0 || ty < 0 || zoom < 0 || zoom >= MAX_PYRAMID_LEVELS) return {};
    const std::string name = "z" + std::to_string(zoom) + "_" + std::to_string(tx) + "_" + std::to_string(ty) + ".jpg";
    const std::string key = hash + "/" + name;
    std::lock_guard<std::mutex> lock(mutex_);
    auto cached = cache_map_.find(key);
    if (cached != cache_map_.end()) {
        cache_.splice(cache_.begin(), cache_, cached->second);
        return cached->second->tile;
    }
    auto ready_it = ready_.find(hash);
    if (hash != active_.hash || ready_it == ready_.end() || zoom > ready_it->second.max_level ||
        failed_reads_.count(key)) {
        return {};
    }
    if (pending_reads_.count(key)) return {};
    pending_reads_.insert(key);
    reads_.push_front({active_, key, cache_dir_ + "/" + hash + "/v3/" + name});
    while (reads_.size() > max_pending_reads_) {
        pending_reads_.erase(reads_.back().key);
        reads_.pop_back();
    }
    wake_.notify_one();
    return {};
}

void TileManager::fail(const Request& req, const std::string& message) {
    if (current(req)) {
        publisher_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::FULL_RES_FAILED, message), req.token);
    }
}

void TileManager::read_worker() {
    while (!stop_) {
        Read read;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [this] { return stop_ || !reads_.empty(); });
            if (stop_) break;
            read = std::move(reads_.front());
            reads_.pop_front();
        }
        WorkPermit work(&stop_, true);
        if (!work) break;

        auto tile = std::make_shared<Tile>();
        std::ifstream file(read.path, std::ios::binary | std::ios::ate);
        if (file) {
            std::streamsize sz = file.tellg();
            if (sz > 0 && sz <= 4 * 1024 * 1024) {
                file.seekg(0, std::ios::beg);
                std::vector<uint8_t> jpeg(static_cast<size_t>(sz));
                if (file.read(reinterpret_cast<char*>(jpeg.data()), sz)) {
                    int w = 0, h = 0;
                    if (decode_jpeg_memory(jpeg.data(), jpeg.size(), tile->rgb, w, h, true) &&
                        w > 0 && h > 0 && w <= TILE_SIZE && h <= TILE_SIZE) {
                        tile->width = w;
                        tile->height = h;
                    } else {
                        tile->rgb.clear();
                    }
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!current(read.request)) continue;
            pending_reads_.erase(read.key);
            if (tile->rgb.empty()) {
                failed_reads_.insert(read.key);
            } else if (!cache_map_.count(read.key)) {
                cache_bytes_ += tile->rgb.size();
                cache_.push_front({read.key, tile});
                cache_map_[read.key] = cache_.begin();
                while (cache_bytes_ > max_cache_bytes_ && !cache_.empty()) {
                    auto last = std::prev(cache_.end());
                    cache_bytes_ -= last->tile->rgb.size();
                    cache_map_.erase(last->key);
                    cache_.erase(last);
                }
            }
        }

        if (tile->rgb.empty()) {
            std::error_code ec;
            fs::remove(fs::path(read.path).parent_path() / "ready.marker", ec);
            fail(read.request, "A cached tile is missing or damaged. Use F5 to regenerate it.");
        } else {
            publisher_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::TILE_AVAILABLE, ""), read.request.token);
        }
    }
}

void TileManager::generate_worker() {
    while (!stop_) {
        Request req;
        std::string cache_dir;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [this] { return stop_ || pending_; });
            if (stop_) break;
            req = active_;
            cache_dir = cache_dir_;
            pending_ = false;
        }
        try {
            WorkPermit work(&stop_, true);
            if (!work) break;

            const auto probe = probe_image(req.path);
            if (!probe || !probe.supports_tiles) {
                fail(req, "Full-resolution tiles are unavailable for this format. Showing the overview.");
                continue;
            }

            // Compute hash off the UI thread if caller left it empty.
            if (req.hash.empty()) {
                if (!compute_file_hash(req.path, req.hash, &stop_) || req.hash.empty()) {
                    fail(req, "Image identity is unavailable. Use F5 to rescan.");
                    continue;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                if (!current(req)) continue;
                active_.hash = req.hash;
            }

            const int expected_max_level = compute_max_level(probe.width, probe.height);
            const fs::path dir = fs::path(cache_dir) / req.hash / "v3";
            int version = 0, w = 0, h = 0, max_lvl = -1;
            {
                std::ifstream marker(dir / "ready.marker");
                marker >> version >> w >> h >> max_lvl;
            }

            bool valid = (version == CACHE_FORMAT_VERSION && w == probe.width &&
                          h == probe.height && max_lvl == expected_max_level);

            // Fast existence check across all pyramid levels (stat only — avoids opening & parsing
            // thousands of JPEG headers while still detecting and repairing deleted tiles).
            if (valid) {
                for (int l = 0; l <= max_lvl && valid; ++l) {
                    const int lw = level_dim(w, l);
                    const int lh = level_dim(h, l);
                    const int nx = (lw + TILE_SIZE - 1) / TILE_SIZE;
                    const int ny = (lh + TILE_SIZE - 1) / TILE_SIZE;
                    for (int ty = 0; ty < ny && valid; ++ty) {
                        for (int tx = 0; tx < nx && valid; ++tx) {
                            std::error_code ec;
                            auto tile_path = dir / ("z" + std::to_string(l) + "_" +
                                                    std::to_string(tx) + "_" + std::to_string(ty) + ".jpg");
                            valid = fs::is_regular_file(tile_path, ec) && !ec;
                        }
                    }
                }
            }

            if (!current(req)) continue;

            int built_max_level = expected_max_level;
            if (valid) {
                std::error_code touch_ec;
                fs::last_write_time(dir / "ready.marker", fs::file_time_type::clock::now(), touch_ec);
            } else if (!generate_tiles(req, probe, built_max_level)) {
                fail(req, "Could not generate image tiles. Check the source image and cache permissions.");
                continue;
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!current(req)) continue;
                ready_[req.hash] = ReadyInfo{probe.width, probe.height, built_max_level};
            }
            // Carry the resolved hash in event.message so MainWindow can attach it if computed here.
            publisher_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::TILES_READY, req.hash), req.token);
        } catch (const std::exception& e) {
            fail(req, e.what());
        }
    }
}

bool TileManager::generate_tiles(const Request& req, const ImageProbe& probe, int& out_max_level) {
    FileStamp before, after;
    std::string hash;
    if (!read_file_stamp(req.path, before) || !compute_file_hash(req.path, hash, &stop_) || hash != req.hash) {
        return false;
    }

    std::string cache_dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cache_dir = cache_dir_;
    }

    const int max_level = compute_max_level(probe.width, probe.height);
    out_max_level = max_level;

    const uint64_t est_bytes = StreamingPyramidBuilder::estimate_memory_bytes(probe.width, probe.height, max_level);
    auto memory = ByteBudget::decode().acquire(est_bytes, &stop_);
    if (!memory) return false;

    const fs::path parent = fs::path(cache_dir) / req.hash;
    const fs::path temporary = parent / ("building-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(req.sequence));
    std::error_code mk_ec;
    fs::create_directories(temporary, mk_ec);
    if (mk_ec) return false;
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{temporary};

    StreamingPyramidBuilder builder(temporary, probe.width, probe.height, max_level);
    auto keep_going = [&]() { return current(req); };
    auto on_progress = [&](int cur_stripe, int total_stripes) {
        publisher_.enqueue(UpdateEvent::make_tile_progress(req.token.image_id, req.path, cur_stripe, total_stripes),
                           req.token);
    };

    bool built = false;
    const auto vp = parse_virtual_image_path(req.path);
    if (vp.is_virtual && vp.kind == ContainerKind::Pdf) {
        const int total_stripes = (probe.height + TILE_SIZE - 1) / TILE_SIZE;
        int streamed_w = 0, streamed_h = 0;
        int rows_pushed = 0;
        built = default_pdf_image_provider().stream_image_rows(
            vp.container_path, vp.obj_num, streamed_w, streamed_h,
            [&](int y, const uint8_t* rgb_row) -> bool {
                if (!keep_going() || streamed_w != probe.width || streamed_h != probe.height) return false;
                if (!builder.push_row(rgb_row)) return false;
                ++rows_pushed;
                if (((y + 1) % TILE_SIZE) == 0 || y + 1 == probe.height) {
                    on_progress((y + 1 + TILE_SIZE - 1) / TILE_SIZE, total_stripes);
                }
                return true;
            }, &stop_);
        if (built) {
            built = (rows_pushed == probe.height) && builder.finish();
        }
    } else if ((vp.is_virtual && vp.kind == ContainerKind::Djvu) ||
               (!vp.is_virtual && probe.format == ImageFormat::DJVU)) {
        const std::string& djvu_path = (vp.is_virtual && vp.kind == ContainerKind::Djvu)
            ? vp.container_path : req.path;
        const int djvu_page = (vp.is_virtual && vp.kind == ContainerKind::Djvu) ? vp.page : 1;
        const int total_stripes = (probe.height + TILE_SIZE - 1) / TILE_SIZE;
        int streamed_w = 0, streamed_h = 0;
        int rows_pushed = 0;
        built = default_djvu_image_provider().stream_page_rows(
            djvu_path, djvu_page, streamed_w, streamed_h,
            [&](int y, const uint8_t* rgb_row) -> bool {
                if (!keep_going() || streamed_w != probe.width || streamed_h != probe.height) return false;
                if (!builder.push_row(rgb_row)) return false;
                ++rows_pushed;
                if (((y + 1) % TILE_SIZE) == 0 || y + 1 == probe.height) {
                    on_progress((y + 1 + TILE_SIZE - 1) / TILE_SIZE, total_stripes);
                }
                return true;
            }, &stop_);
        if (built) {
            built = (rows_pushed == probe.height) && builder.finish();
        }
    } else {
        std::string stream_path = req.path;
        int tiff_page = 1;
        if (vp.is_virtual) {
            if (vp.kind == ContainerKind::MultiTiff) {
                stream_path = vp.container_path;
                tiff_page = vp.page;
            } else if (!default_archive_image_provider().materialize_member_file(
                    vp.container_path, vp.member_path, stream_path, &stop_) || stream_path.empty()) {
                return false;
            }
        }
        switch (probe.format) {
            case ImageFormat::PNG:
                built = stream_png_to_pyramid(stream_path, builder, keep_going, on_progress);
                break;
            case ImageFormat::JPEG:
                built = stream_jpeg_to_pyramid(stream_path, probe.orientation, builder, keep_going, on_progress, &stop_);
                break;
            case ImageFormat::RAW:
                built = stream_raw_to_pyramid(stream_path, probe.orientation, builder, keep_going, on_progress, &stop_);
                break;
            case ImageFormat::TIFF:
                built = stream_tiff_to_pyramid(stream_path, builder, keep_going, on_progress, tiff_page);
                break;
            case ImageFormat::WEBP:
                built = stream_webp_to_pyramid(stream_path, builder, keep_going, on_progress);
                break;
#ifdef PICEXPLORE_HAVE_OPENJPEG
            case ImageFormat::JP2:
                built = stream_jp2_to_pyramid(stream_path, builder, keep_going, on_progress);
                break;
#endif
            case ImageFormat::OTHER:
                built = stream_bmp_to_pyramid(stream_path, builder, keep_going, on_progress);
                break;
            default:
                return false;
        }
    }

    if (!built || !current(req) || !read_file_stamp(req.path, after) || before != after) {
        return false;
    }

    {
        std::ofstream marker(temporary / "ready.marker", std::ios::binary | std::ios::trunc);
        marker << CACHE_FORMAT_VERSION << ' ' << probe.width << ' ' << probe.height << ' ' << max_level << '\n';
        marker.close();
        if (!marker) return false;
    }

    std::error_code ec;
    const fs::path final_dir = parent / "v3";
    const fs::path old_dir = parent / ("old-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(req.sequence));
    if (fs::exists(final_dir, ec)) {
        fs::rename(final_dir, old_dir, ec);
        if (ec) {
            ec.clear();
            fs::remove_all(final_dir, ec);
        }
    }
    fs::rename(temporary, final_dir, ec);
    if (ec) {
        // Restore previous directory if rename failed
        std::error_code restore_ec;
        if (fs::exists(old_dir, restore_ec)) fs::rename(old_dir, final_dir, restore_ec);
        return false;
    }
    std::error_code rm_ec;
    fs::remove_all(old_dir, rm_ec);
    const uint64_t quota = disk_cache_quota_bytes_.load(std::memory_order_relaxed);
    if (quota > 0) {
        enforce_disk_cache_quota(cache_dir, quota, req.hash);
    }
    return true;
}
