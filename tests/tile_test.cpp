#include "gui/tile_manager.h"
#include "utils.h"
#include "stb_image_write.h"
#include <tiffio.h>
#include <png.h>
#include <webp/encode.h>
#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif
#ifdef PICEXPLORE_HAVE_LCMS2
#include <lcms2.h>
#endif
#include <cstring>
#include <zlib.h>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

bool write_test_tiff(const std::string& path, int w, int h, bool tiled) {
    TIFF* tif = TIFFOpen(path.c_str(), "w");
    if (!tif) return false;
    TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, w);
    TIFFSetField(tif, TIFFTAG_IMAGELENGTH, h);
    TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
    TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
    TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
    TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
    TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
    if (tiled) {
        const uint32_t tw = 256, th = 256;
        TIFFSetField(tif, TIFFTAG_TILEWIDTH, tw);
        TIFFSetField(tif, TIFFTAG_TILELENGTH, th);
        std::vector<uint8_t> tile(tw * th * 3, 0);
        for (int ty = 0; ty < h; ty += static_cast<int>(th)) {
            for (int tx = 0; tx < w; tx += static_cast<int>(tw)) {
                for (uint32_t y = 0; y < th; ++y) {
                    for (uint32_t x = 0; x < tw; ++x) {
                        size_t off = (static_cast<size_t>(y) * tw + x) * 3;
                        tile[off + 0] = 60;
                        tile[off + 1] = 140;
                        tile[off + 2] = 220;
                    }
                }
                if (TIFFWriteTile(tif, tile.data(), tx, ty, 0, 0) < 0) {
                    TIFFClose(tif);
                    return false;
                }
            }
        }
    } else {
        TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, 64);
        std::vector<uint8_t> row(static_cast<size_t>(w) * 3);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                row[static_cast<size_t>(x) * 3 + 0] = 200;
                row[static_cast<size_t>(x) * 3 + 1] = 90;
                row[static_cast<size_t>(x) * 3 + 2] = 40;
            }
            if (TIFFWriteScanline(tif, row.data(), y, 0) < 0) {
                TIFFClose(tif);
                return false;
            }
        }
    }
    TIFFClose(tif);
    return true;
}

} // namespace

int main() {
    char pattern[] = "/tmp/px-tiles-XXXXXX";
    const std::string root = mkdtemp(pattern);
    const std::string png_path = root + "/image.png";
    const std::string jpg_path = root + "/photo.jpg";
    const std::string tif_strip_path = root + "/strip.tif";
    const std::string tif_tiled_path = root + "/tiled.tif";

    // 1. PNG (520x530 -> 2x2 tiles at z0, 1x1 tile at z1 of size 260x265)
    std::vector<uint8_t> rgb(520 * 530 * 3, 100);
    assert(stbi_write_png(png_path.c_str(), 520, 530, 3, rgb.data(), 520 * 3));
    std::string png_hash;
    assert(compute_file_hash(png_path, png_hash));

    moodycamel::ConcurrentQueue<UpdateEvent> queue;
    std::string last_ready_hash;
    auto until = [&](auto check) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        do {
            UpdateEvent event;
            while (queue.try_dequeue(event)) {
                assert(event.type != UpdateEvent::Type::FULL_RES_FAILED);
                if (event.type == UpdateEvent::Type::TILES_READY && !event.message.empty()) {
                    last_ready_hash = event.message;
                }
            }
            if (check()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (std::chrono::steady_clock::now() < deadline);
        assert(false && "tile load timed out");
    };

    {
        TileManager tiles(queue, 3);
        assert(tiles.max_cached_tiles() >= 512);
        tiles.init(root);
        tiles.request_tiles(5, png_path, png_hash, 1, 1);
        until([&] { return tiles.are_tiles_ready(png_hash); });
        assert(tiles.max_zoom_level(png_hash) == 1);
        assert(fs::exists(root + "/tiles/" + png_hash + "/v3/ready.marker"));
        assert(fs::exists(root + "/tiles/" + png_hash + "/v3/z0_1_1.jpg"));
        assert(fs::exists(root + "/tiles/" + png_hash + "/v3/z1_0_0.jpg"));

        // Level 0 edge tile (8x18)
        auto first = tiles.get_tile(png_hash, 1, 1, 0);
        assert(!first); // cache miss returns immediately and schedules I/O
        until([&] { first = tiles.get_tile(png_hash, 1, 1, 0); return bool(first); });
        assert(first->width == 8 && first->height == 18 && first->rgb.size() == 8 * 18 * 3);
        assert(tiles.get_tile(png_hash, 1, 1, 0) == first); // cache hit shares immutable pixels
        assert(tiles.get_cached_tile_only(png_hash, 1, 1, 0) == first);

        // Level 1 coarse pyramid tile (260x265)
        assert(!tiles.get_cached_tile_only(png_hash, 0, 0, 1));
        std::shared_ptr<const TileManager::Tile> coarse;
        until([&] { coarse = tiles.get_tile(png_hash, 0, 0, 1); return bool(coarse); });
        assert(coarse->width == 260 && coarse->height == 265);
        assert(coarse->rgb.size() == 260 * 265 * 3);
        assert(std::abs(int(coarse->rgb[0]) - 100) <= 4);
        tiles.cancel();
    }

    // 2. Incomplete on-disk caches are regenerated before readiness is announced.
    fs::remove(root + "/tiles/" + png_hash + "/v3/z1_0_0.jpg");
    {
        TileManager tiles(queue, 3);
        assert(tiles.max_cached_tiles() >= 512);
        tiles.init(root);
        tiles.request_tiles(5, png_path, png_hash, 1, 2);
        until([&] { return tiles.are_tiles_ready(png_hash); });
        assert(fs::exists(root + "/tiles/" + png_hash + "/v3/z1_0_0.jpg"));
    }

    // 3. Streaming JPEG tiling with multi-level pyramid (1100x600 -> z0, z1, z2) + auto-hash.
    {
        const int jw = 1100, jh = 600;
        std::vector<uint8_t> jrgb(static_cast<size_t>(jw) * jh * 3);
        for (int y = 0; y < jh; ++y) {
            for (int x = 0; x < jw; ++x) {
                size_t off = (static_cast<size_t>(y) * jw + x) * 3;
                jrgb[off + 0] = 50;
                jrgb[off + 1] = 180;
                jrgb[off + 2] = 90;
            }
        }
        auto jbytes = encode_jpeg(jrgb.data(), jw, jh, 92);
        std::ofstream jf(jpg_path, std::ios::binary);
        jf.write(reinterpret_cast<const char*>(jbytes.data()), jbytes.size());
        jf.close();

        ImageProbe probe = probe_image(jpg_path);
        assert(probe.width == jw && probe.height == jh && probe.supports_tiles);

        std::string expected_hash;
        assert(compute_file_hash(jpg_path, expected_hash));

        TileManager tiles(queue, 4);
        tiles.init(root);
        last_ready_hash.clear();
        // Pass empty hash so TileManager computes it off the UI thread.
        tiles.request_tiles(6, jpg_path, "", 1, 1);
        until([&] { return !last_ready_hash.empty() && tiles.are_tiles_ready(last_ready_hash); });
        assert(last_ready_hash == expected_hash);
        assert(tiles.max_zoom_level(expected_hash) == 2); // 1100->550->275

        std::shared_ptr<const TileManager::Tile> z2;
        until([&] { z2 = tiles.get_tile(expected_hash, 0, 0, 2); return bool(z2); });
        assert(z2->width == 275 && z2->height == 150);
        assert(std::abs(int(z2->rgb[0]) - 50) <= 6);
        assert(std::abs(int(z2->rgb[1]) - 180) <= 6);
        assert(std::abs(int(z2->rgb[2]) - 90) <= 6);
    }

    // 4. Streaming TIFF tiling (strip TIFF and tiled TIFF)
    {
        assert(write_test_tiff(tif_strip_path, 600, 560, false));
        assert(write_test_tiff(tif_tiled_path, 600, 560, true));

        ImageProbe ps = probe_image(tif_strip_path);
        ImageProbe pt = probe_image(tif_tiled_path);
        assert(ps.width == 600 && ps.height == 560 && ps.supports_tiles);
        assert(pt.width == 600 && pt.height == 560 && pt.supports_tiles);

        std::string hs, ht;
        assert(compute_file_hash(tif_strip_path, hs));
        assert(compute_file_hash(tif_tiled_path, ht));

        TileManager tiles(queue, 5);
        tiles.init(root);

        tiles.request_tiles(7, tif_strip_path, hs, 1, 1);
        until([&] { return tiles.are_tiles_ready(hs); });
        assert(tiles.max_zoom_level(hs) == 1);
        std::shared_ptr<const TileManager::Tile> strip_tile;
        until([&] { strip_tile = tiles.get_tile(hs, 1, 1, 0); return bool(strip_tile); });
        assert(strip_tile->width == 88 && strip_tile->height == 48);
        assert(std::abs(int(strip_tile->rgb[0]) - 200) <= 6);
        assert(std::abs(int(strip_tile->rgb[1]) - 90) <= 6);
        assert(std::abs(int(strip_tile->rgb[2]) - 40) <= 6);

        tiles.request_tiles(8, tif_tiled_path, ht, 1, 2);
        until([&] { return tiles.are_tiles_ready(ht); });
        std::shared_ptr<const TileManager::Tile> tiled_tile;
        until([&] { tiled_tile = tiles.get_tile(ht, 0, 0, 1); return bool(tiled_tile); });
        assert(tiled_tile->width == 300 && tiled_tile->height == 280);
        assert(std::abs(int(tiled_tile->rgb[0]) - 60) <= 6);
        assert(std::abs(int(tiled_tile->rgb[1]) - 140) <= 6);
        assert(std::abs(int(tiled_tile->rgb[2]) - 220) <= 6);
    }

    // 5. Streaming virtual PDF tiling (DCTDecode + FlateDecode)
    {
        // Reuse jpg_path bytes for DCTDecode and zlib-compress RGB for FlateDecode
        std::ifstream jf(jpg_path, std::ios::binary);
        std::vector<uint8_t> jpg_bytes((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
        assert(!jpg_bytes.empty());

        std::vector<uint8_t> flate_rgb(600 * 560 * 3);
        for (size_t i = 0; i < 600 * 560; ++i) {
            flate_rgb[i * 3 + 0] = 30;
            flate_rgb[i * 3 + 1] = 110;
            flate_rgb[i * 3 + 2] = 210;
        }
        uLongf zlen = compressBound(static_cast<uLong>(flate_rgb.size()));
        std::vector<uint8_t> zbytes(zlen);
        assert(compress2(zbytes.data(), &zlen, flate_rgb.data(), static_cast<uLong>(flate_rgb.size()), 6) == Z_OK);
        zbytes.resize(zlen);

        // Build a minimal valid PDF with obj 4 (DCTDecode 1100x600) and obj 5 (FlateDecode 600x560)
        std::string pdf = "%PDF-1.4\n";
        std::vector<size_t> offs(6, 0);
        auto add_raw = [&](int id, const std::string& body) {
            offs[id] = pdf.size();
            pdf += std::to_string(id) + " 0 obj\n" + body + "\nendobj\n";
        };
        auto add_stm = [&](int id, const std::string& dict, const std::vector<uint8_t>& stm) {
            offs[id] = pdf.size();
            pdf += std::to_string(id) + " 0 obj\n<< " + dict + " /Length " + std::to_string(stm.size()) + " >>\nstream\n";
            pdf.append(reinterpret_cast<const char*>(stm.data()), stm.size());
            pdf += "\nendstream\nendobj\n";
        };
        add_raw(1, "<< /Type /Catalog /Pages 2 0 R >>");
        add_raw(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        add_raw(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << /Im0 4 0 R /Im1 5 0 R >> >> >>");
        add_stm(4, "/Type /XObject /Subtype /Image /Width 1100 /Height 600 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode", jpg_bytes);
        add_stm(5, "/Type /XObject /Subtype /Image /Width 600 /Height 560 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode", zbytes);
        const size_t xref_off = pdf.size();
        pdf += "xref\n0 6\n0000000000 65535 f \n";
        for (int i = 1; i <= 5; ++i) {
            char line[32];
            snprintf(line, sizeof(line), "%010zu 00000 n \n", offs[i]);
            pdf += line;
        }
        pdf += "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" + std::to_string(xref_off) + "\n%%EOF\n";

        const std::string pdf_path = normalize_path(root + "/embedded_tiles.pdf");
        {
            std::ofstream pf(pdf_path, std::ios::binary | std::ios::trunc);
            pf.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
            assert(pf.good());
        }

        const std::string v_dct = make_virtual_pdf_path(pdf_path, 1, 4, "jpg");
        const std::string v_flate = make_virtual_pdf_path(pdf_path, 1, 5, "png");

        const ImageProbe p_dct = probe_image(v_dct);
        const ImageProbe p_flate = probe_image(v_flate);
        assert(p_dct && p_dct.width == 1100 && p_dct.height == 600 && p_dct.supports_tiles);
        assert(p_flate && p_flate.width == 600 && p_flate.height == 560 && p_flate.supports_tiles);

        std::string h_dct, h_flate;
        assert(compute_file_hash(v_dct, h_dct));
        assert(compute_file_hash(v_flate, h_flate));

        TileManager tiles(queue, 7);
        tiles.init(root + "/pdf_tiles");

        last_ready_hash.clear();
        tiles.request_tiles(9, v_dct, "", 1, 1);
        until([&] { return !last_ready_hash.empty() && tiles.are_tiles_ready(last_ready_hash); });
        assert(last_ready_hash == h_dct);
        assert(tiles.max_zoom_level(h_dct) == 2);
        std::shared_ptr<const TileManager::Tile> pdf_dct_z2;
        until([&] { pdf_dct_z2 = tiles.get_tile(h_dct, 0, 0, 2); return bool(pdf_dct_z2); });
        assert(pdf_dct_z2->width == 275 && pdf_dct_z2->height == 150);
        assert(std::abs(int(pdf_dct_z2->rgb[0]) - 50) <= 6);
        assert(std::abs(int(pdf_dct_z2->rgb[1]) - 180) <= 6);
        assert(std::abs(int(pdf_dct_z2->rgb[2]) - 90) <= 6);

        tiles.request_tiles(10, v_flate, h_flate, 1, 2);
        until([&] { return tiles.are_tiles_ready(h_flate); });
        assert(tiles.max_zoom_level(h_flate) == 1);
        std::shared_ptr<const TileManager::Tile> pdf_flate_z1;
        until([&] { pdf_flate_z1 = tiles.get_tile(h_flate, 0, 0, 1); return bool(pdf_flate_z1); });
        assert(pdf_flate_z1->width == 300 && pdf_flate_z1->height == 280);
        assert(std::abs(int(pdf_flate_z1->rgb[0]) - 30) <= 6);
        assert(std::abs(int(pdf_flate_z1->rgb[1]) - 110) <= 6);
        assert(std::abs(int(pdf_flate_z1->rgb[2]) - 210) <= 6);
    }

    // 5b. Streaming WebP (band cropping) and uncompressed BMP (row streaming) pyramids.
    {
        const int W = 600, H = 540;
        std::vector<uint8_t> rgb_w(static_cast<size_t>(W) * H * 3);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                size_t off = (static_cast<size_t>(y) * W + x) * 3;
                rgb_w[off + 0] = 40;
                rgb_w[off + 1] = 170;
                rgb_w[off + 2] = 220;
            }
        }
        const std::string webp_path = root + "/tiled.webp";
        uint8_t* enc = nullptr;
        size_t enc_sz = WebPEncodeLosslessRGB(rgb_w.data(), W, H, W * 3, &enc);
        assert(enc && enc_sz > 0);
        std::ofstream wf(webp_path, std::ios::binary);
        wf.write(reinterpret_cast<const char*>(enc), static_cast<std::streamsize>(enc_sz));
        wf.close();
        WebPFree(enc);

        const std::string bmp_path = root + "/tiled.bmp";
        assert(stbi_write_bmp(bmp_path.c_str(), W, H, 3, rgb_w.data()));

        std::string h_webp, h_bmp;
        assert(compute_file_hash(webp_path, h_webp));
        assert(compute_file_hash(bmp_path, h_bmp));

        TileManager tiles(queue, 8);
        tiles.init(root + "/wb_tiles");
        tiles.request_tiles(11, webp_path, h_webp, 1, 1);
        until([&] { return tiles.are_tiles_ready(h_webp); });
        std::shared_ptr<const TileManager::Tile> wt;
        until([&] { wt = tiles.get_tile(h_webp, 0, 0, 1); return bool(wt); });
        assert(wt->width == 300 && wt->height == 270);
        assert(std::abs(int(wt->rgb[0]) - 40) <= 6 && std::abs(int(wt->rgb[1]) - 170) <= 6 && std::abs(int(wt->rgb[2]) - 220) <= 6);

        tiles.request_tiles(12, bmp_path, h_bmp, 1, 2);
        until([&] { return tiles.are_tiles_ready(h_bmp); });
        std::shared_ptr<const TileManager::Tile> bt;
        until([&] { bt = tiles.get_tile(h_bmp, 0, 0, 1); return bool(bt); });
        assert(bt->width == 300 && bt->height == 270);
        assert(std::abs(int(bt->rgb[0]) - 40) <= 6 && std::abs(int(bt->rgb[1]) - 170) <= 6 && std::abs(int(bt->rgb[2]) - 220) <= 6);

#ifdef PICEXPLORE_HAVE_OPENJPEG
        // Standalone JP2 banded streaming pyramid
        const std::string jp2_path = root + "/tiled.jp2";
        opj_image_cmptparm_t cmpt[3]{};
        for (int c = 0; c < 3; ++c) {
            cmpt[c].dx = 1; cmpt[c].dy = 1; cmpt[c].w = W; cmpt[c].h = H; cmpt[c].prec = 8; cmpt[c].sgnd = 0;
        }
        opj_image_t* jimg = opj_image_create(3, cmpt, OPJ_CLRSPC_SRGB);
        jimg->x0 = 0; jimg->y0 = 0; jimg->x1 = W; jimg->y1 = H;
        for (int i = 0; i < W * H; ++i) {
            jimg->comps[0].data[i] = 40;
            jimg->comps[1].data[i] = 170;
            jimg->comps[2].data[i] = 220;
        }
        opj_stream_t* jst = opj_stream_create_default_file_stream(jp2_path.c_str(), OPJ_FALSE);
        opj_codec_t* jenc = opj_create_compress(OPJ_CODEC_JP2);
        opj_cparameters_t jcp{};
        opj_set_default_encoder_parameters(&jcp);
        assert(opj_setup_encoder(jenc, &jcp, jimg));
        assert(opj_start_compress(jenc, jimg, jst));
        assert(opj_encode(jenc, jst));
        assert(opj_end_compress(jenc, jst));
        opj_destroy_codec(jenc);
        opj_stream_destroy(jst);
        opj_image_destroy(jimg);

        std::string h_jp2;
        assert(compute_file_hash(jp2_path, h_jp2));
        tiles.request_tiles(13, jp2_path, h_jp2, 1, 3);
        until([&] { return tiles.are_tiles_ready(h_jp2); });
        std::shared_ptr<const TileManager::Tile> jt;
        until([&] { jt = tiles.get_tile(h_jp2, 0, 0, 1); return bool(jt); });
        assert(jt->width == 300 && jt->height == 270);
        assert(std::abs(int(jt->rgb[0]) - 40) <= 8 && std::abs(int(jt->rgb[1]) - 170) <= 8 && std::abs(int(jt->rgb[2]) - 220) <= 8);
#endif
        // Camera RAW embedded JPEG streaming pyramid (.raf)
        {
            std::vector<uint8_t> raw_rgb(size_t(W) * H * 3);
            for (size_t i = 0; i < size_t(W) * H; ++i) {
                raw_rgb[i * 3 + 0] = 30;
                raw_rgb[i * 3 + 1] = 200;
                raw_rgb[i * 3 + 2] = 60;
            }
            auto jpg = encode_jpeg(raw_rgb.data(), W, H, 92);
            const uint32_t joff = 0xA0;
            const uint32_t jsz = static_cast<uint32_t>(jpg.size());
            std::vector<uint8_t> raf(joff + jsz, 0);
            std::memcpy(raf.data(), "FUJIFILMCCD-RAW ", 16);
            raf[0x54] = uint8_t((joff >> 24) & 0xFF); raf[0x55] = uint8_t((joff >> 16) & 0xFF);
            raf[0x56] = uint8_t((joff >> 8) & 0xFF);  raf[0x57] = uint8_t(joff & 0xFF);
            raf[0x58] = uint8_t((jsz >> 24) & 0xFF);  raf[0x59] = uint8_t((jsz >> 16) & 0xFF);
            raf[0x5A] = uint8_t((jsz >> 8) & 0xFF);   raf[0x5B] = uint8_t(jsz & 0xFF);
            std::memcpy(raf.data() + joff, jpg.data(), jsz);
            const std::string raf_path = root + "/tiled.raf";
            {
                std::ofstream out(raf_path, std::ios::binary);
                out.write(reinterpret_cast<const char*>(raf.data()), static_cast<std::streamsize>(raf.size()));
            }
            const auto rp = probe_image(raf_path);
            assert(rp && rp.format == ImageFormat::RAW && rp.supports_tiles && rp.width == W && rp.height == H);
            std::string h_raf;
            assert(compute_file_hash(raf_path, h_raf));
            tiles.request_tiles(14, raf_path, h_raf, 1, 4);
            until([&] { return tiles.are_tiles_ready(h_raf); });
            std::shared_ptr<const TileManager::Tile> rt;
            until([&] { rt = tiles.get_tile(h_raf, 0, 0, 1); return bool(rt); });
            assert(rt->width == 300 && rt->height == 270);
            assert(rt->rgb[1] > 170 && rt->rgb[0] < 60 && rt->rgb[2] < 90);
        }
#ifdef PICEXPLORE_HAVE_LCMS2
        // TileManager ICC consistency: R<->B swapped ICC profile on PNG must produce blue tiles from red pixels
        {
            cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
            cmsCIExyYTRIPLE swapped_prim = {
                {0.1500, 0.0600, 1.0},
                {0.3000, 0.6000, 1.0},
                {0.6400, 0.3300, 1.0}
            };
            cmsToneCurve* gamma = cmsBuildGamma(nullptr, 2.2);
            cmsToneCurve* curves[3] = {gamma, gamma, gamma};
            cmsHPROFILE prof = cmsCreateRGBProfile(&d65, &swapped_prim, curves);
            cmsFreeToneCurve(gamma);
            cmsUInt32Number ilen = 0;
            assert(cmsSaveProfileToMem(prof, nullptr, &ilen) && ilen >= 128);
            std::vector<uint8_t> icc(ilen);
            assert(cmsSaveProfileToMem(prof, icc.data(), &ilen));
            cmsCloseProfile(prof);

            const std::string icc_png = root + "/tiled_icc.png";
            std::vector<uint8_t> red_row(size_t(W) * 3);
            for (int x = 0; x < W; ++x) { red_row[x * 3 + 0] = 240; red_row[x * 3 + 1] = 10; red_row[x * 3 + 2] = 10; }
            FILE* fp = fopen(icc_png.c_str(), "wb");
            png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
            png_infop info = png_create_info_struct(png);
            png_init_io(png, fp);
            png_set_IHDR(png, info, W, H, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                         PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
            png_set_iCCP(png, info, "SwappedRB", PNG_COMPRESSION_TYPE_BASE,
                         icc.data(), static_cast<png_uint_32>(icc.size()));
            png_write_info(png, info);
            for (int y = 0; y < H; ++y) png_write_row(png, red_row.data());
            png_write_end(png, nullptr);
            png_destroy_write_struct(&png, &info);
            fclose(fp);

            std::string h_icc;
            assert(compute_file_hash(icc_png, h_icc));
            tiles.request_tiles(15, icc_png, h_icc, 1, 5);
            until([&] { return tiles.are_tiles_ready(h_icc); });
            std::shared_ptr<const TileManager::Tile> it;
            until([&] { it = tiles.get_tile(h_icc, 0, 0, 1); return bool(it); });
            assert(it->rgb[2] > 180 && it->rgb[0] < 60);
        }
#endif
    }

    // 6. A failed destination must not leave a successful completion marker.
    {
        std::ofstream(root + "/blocked") << "not a directory";
        TileManager tiles(queue, 6);
        tiles.init(root + "/blocked");
        tiles.request_tiles(5, png_path, png_hash, 1, 3);
        bool failed = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!failed && std::chrono::steady_clock::now() < deadline) {
            UpdateEvent event;
            while (queue.try_dequeue(event)) {
                if (event.type == UpdateEvent::Type::FULL_RES_FAILED) failed = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(failed && !tiles.are_tiles_ready(png_hash));
    }

    // 7. Tile disk cache inspection, LRU quota eviction, keep_hash protection, and clear.
    {
        const std::string qdir = root + "/quota_tiles";
        auto make_pyramid = [&](const std::string& h, size_t payload_bytes, std::chrono::seconds age_offset) {
            const fs::path v3 = fs::path(qdir) / h / "v3";
            fs::create_directories(v3);
            std::ofstream tile(v3 / "z0_0_0.jpg", std::ios::binary | std::ios::trunc);
            std::string blob(payload_bytes, 'x');
            tile.write(blob.data(), static_cast<std::streamsize>(blob.size()));
            tile.close();
            std::ofstream marker(v3 / "ready.marker", std::ios::binary | std::ios::trunc);
            marker << "3 512 512 0\n";
            marker.close();
            std::error_code ec;
            fs::last_write_time(v3 / "ready.marker", fs::file_time_type::clock::now() - age_offset, ec);
        };

        make_pyramid("oldest_hash", 10000, std::chrono::seconds(300));
        make_pyramid("middle_hash", 10000, std::chrono::seconds(200));
        make_pyramid("newest_hash", 10000, std::chrono::seconds(100));

        const auto stats = TileManager::inspect_disk_cache(qdir);
        assert(stats.pyramid_count == 3);
        assert(stats.file_count == 6);
        assert(stats.total_bytes >= 30000);

        // Enforce quota allowing 2 pyramids (~22 KB): oldest_hash must be evicted, keep_hash protected
        const uint64_t freed1 = TileManager::enforce_disk_cache_quota(qdir, 22000, "newest_hash");
        assert(freed1 >= 10000);
        assert(!fs::exists(fs::path(qdir) / "oldest_hash"));
        assert(fs::exists(fs::path(qdir) / "middle_hash"));
        assert(fs::exists(fs::path(qdir) / "newest_hash"));

        // Enforce quota protecting middle_hash even though it's older than newest_hash
        const uint64_t freed2 = TileManager::enforce_disk_cache_quota(qdir, 12000, "middle_hash");
        assert(freed2 >= 10000);
        assert(fs::exists(fs::path(qdir) / "middle_hash"));
        assert(!fs::exists(fs::path(qdir) / "newest_hash"));

        // Clear remaining disk cache
        const uint64_t cleared = TileManager::clear_disk_cache(qdir);
        assert(cleared >= 10000);
        const auto after_clear = TileManager::inspect_disk_cache(qdir);
        assert(after_clear.pyramid_count == 0);
        assert(after_clear.total_bytes == 0);
    }

    fs::remove_all(root);
    return 0;
}
