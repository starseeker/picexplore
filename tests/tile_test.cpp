#include "gui/tile_manager.h"
#include "utils.h"
#include "stb_image_write.h"
#include <tiffio.h>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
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

    // 5. A failed destination must not leave a successful completion marker.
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

    fs::remove_all(root);
    return 0;
}
