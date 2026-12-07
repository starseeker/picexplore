#include "platform.h"
#include "utils.h"
#include <tiffio.h>
#include <webp/encode.h>
#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif
#include "gui/full_res_loader.h"
#include "gui/thumbnail_pipeline.h"
#include "stb_image_write.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <unistd.h>
namespace fs = std::filesystem;
static void write(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}
int main() {
    char pattern[] = "/tmp/px-decoder-XXXXXX";
    const std::string root = mkdtemp(pattern);
    const std::vector<std::vector<int>> expected = {
        {0,1,2,3,4,5}, {1,0,3,2,5,4}, {5,4,3,2,1,0}, {4,5,2,3,0,1},
        {0,2,4,1,3,5}, {4,2,0,5,3,1}, {5,3,1,4,2,0}, {1,3,5,0,2,4}
    };
    for (int o = 1; o <= 8; ++o) {
        std::vector<uint8_t> rgb;
        for (int i = 0; i < 6; ++i) for (int c = 0; c < 3; ++c) rgb.push_back(i);
        int w = 2, h = 3;
        orient_rgb(rgb, w, h, o);
        assert(w == (o >= 5 ? 3 : 2) && h == (o >= 5 ? 2 : 3));
        for (int i = 0; i < 6; ++i) assert(rgb[i * 3] == expected[o - 1][i]);
    }
    const auto jpeg = encode_jpeg(std::vector<uint8_t>(30 * 20 * 3, 100).data(), 30, 20);
    // Minimal EXIF APP1 with orientation=6. Identify and pixels must agree.
    const std::vector<uint8_t> exif = {0xff,0xe1,0,34,'E','x','i','f',0,0,'I','I',42,0,8,0,0,0,
        1,0,0x12,1,3,0,1,0,0,0,6,0,0,0,0,0,0,0};
    auto rotated = jpeg;
    rotated.insert(rotated.begin() + 2, exif.begin(), exif.end());
    write(root + "/rotated.png", rotated); // Content identification, regardless of extension.
    const auto probe = probe_image(root + "/rotated.png");
    assert(probe && probe.format == ImageFormat::JPEG && probe.orientation == 6);
    assert(probe.width == 20 && probe.height == 30);
    auto decoded = decode_image(root + "/rotated.png");
    assert(decoded && decoded.width == 20 && decoded.height == 30);
    decoded = decode_image(root + "/rotated.png", 10, 10);
    assert(decoded && decoded.width <= 10 && decoded.height <= 10 && decoded.height > decoded.width);
    std::vector<uint8_t> png(517 * 513 * 3, 73);
    assert(stbi_write_png((root + "/pixels.jpg").c_str(), 517, 513, 3, png.data(), 517 * 3));
    assert(probe_image(root + "/pixels.jpg").supports_tiles);
    decoded = decode_image(root + "/pixels.jpg", 31, 31);
    assert(decoded && decoded.width <= 31 && decoded.height <= 31);
    for (auto value : decoded.rgb) assert(value == 73);
    fs::copy(root + "/pixels.jpg", root + "/broken.png");
    fs::resize_file(root + "/broken.png", 50);
    assert(!decode_image(root + "/broken.png", 20, 20));
    write(root + "/bad.jpg", {0xff,0xd8,0,1,2});
    assert(!probe_image(root + "/bad.jpg"));
    std::string partial_hash = "old";
    assert(!compute_file_hash(root, partial_hash) && partial_hash.empty());
    std::atomic<bool> cancelled{true};
    assert(!compute_file_hash(root + "/pixels.jpg", partial_hash, &cancelled) && partial_hash.empty());
    assert(decode_image(root + "/pixels.jpg", 20, 20, &cancelled).status == DecodeStatus::CANCELLED);

    // Single-read bytes+hash matches compute_file_hash() and decodes identically from memory.
    {
        std::string h_file, h_mem;
        std::vector<uint8_t> bytes;
        assert(compute_file_hash(root + "/rotated.png", h_file));
        assert(read_and_hash_image_bytes(root + "/rotated.png", bytes, h_mem));
        assert(h_file == h_mem && !bytes.empty());
        auto d_mem = decode_image_memory(bytes.data(), bytes.size(), "", 10, 10);
        assert(d_mem && d_mem.source.width == 20 && d_mem.source.height == 30 && d_mem.height > d_mem.width);

        // Single-open BMP probe and JPEG with >64KB padding before SOF (fallback path).
        std::vector<uint8_t> bmp_px(19 * 11 * 3, 42);
        assert(stbi_write_bmp((root + "/sample.bmp").c_str(), 19, 11, 3, bmp_px.data()));
        const auto bmp_probe = probe_image(root + "/sample.bmp");
        assert(bmp_probe && bmp_probe.format == ImageFormat::OTHER &&
               bmp_probe.width == 19 && bmp_probe.height == 11);

        // Construct a JPEG with two 40KB APP15 padding segments before SOF (>64KB total).
        auto big_hdr_jpg = jpeg;
        std::vector<uint8_t> pad_seg(40000, 0);
        pad_seg[0] = 0xFF; pad_seg[1] = 0xEF; // APP15
        uint16_t seg_len = static_cast<uint16_t>(pad_seg.size() - 2);
        pad_seg[2] = static_cast<uint8_t>(seg_len >> 8);
        pad_seg[3] = static_cast<uint8_t>(seg_len & 0xFF);
        big_hdr_jpg.insert(big_hdr_jpg.begin() + 2, pad_seg.begin(), pad_seg.end());
        big_hdr_jpg.insert(big_hdr_jpg.begin() + 2, pad_seg.begin(), pad_seg.end());
        write(root + "/deep_sof.jpg", big_hdr_jpg);
        const auto deep_probe = probe_image(root + "/deep_sof.jpg");
        assert(deep_probe && deep_probe.format == ImageFormat::JPEG &&
               deep_probe.width == 30 && deep_probe.height == 20);
    }

    // ThumbnailPipeline populates orig_width/orig_height on THUMB_RGB_READY for lazy backfill.
    {
        moodycamel::ConcurrentQueue<UpdateEvent> tq;
        ThumbnailPipeline tp(tq, root + "/thumb_cache.db");
        tp.start(1);
        tp.request_thumbnail(42, root + "/rotated.png", "", ThumbQuality::SMALL, true, 1, 64, 64, 1);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool got_thumb = false;
        while (std::chrono::steady_clock::now() < deadline && !got_thumb) {
            UpdateEvent ev;
            if (tq.try_dequeue(ev)) {
                if (ev.type == UpdateEvent::Type::THUMB_RGB_READY) {
                    assert(ev.job.image_id == 42);
                    assert(ev.thumb_rgb.orig_width == 20 && ev.thumb_rgb.orig_height == 30);
                    got_thumb = true;
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        tp.stop();
        assert(got_thumb);
    }

    // Platform storage detection & DeviceReadGuard sanity checks
    {
        auto missing_info = platform::query_device_storage(root + "/does_not_exist_xyz");
        assert(missing_info.device_id == 0 && !missing_info.rotational);
        assert(!platform::is_device_rotational(0));
        platform::DeviceReadGuard zero_guard(0);
        assert(!zero_guard.is_serialized());

        auto tmp_info = platform::query_device_storage(root);
        assert(tmp_info.device_id != 0);
        platform::DeviceReadGuard tmp_guard(tmp_info.device_id);
        assert(tmp_guard.is_serialized() == tmp_info.rotational);
        tmp_guard.unlock();
        assert(!tmp_guard.is_serialized());
    }

    // Streaming bounded-memory thumbnail decode for >16MP TIFF (e.g. 4200x4200 = 17.64MP)
    {
        const std::string big_tif = root + "/huge_scan.tif";
        TIFF* tif = TIFFOpen(big_tif.c_str(), "w");
        assert(tif != nullptr);
        const uint32_t W = 4200, H = 4200;
        TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, W);
        TIFFSetField(tif, TIFFTAG_IMAGELENGTH, H);
        TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
        TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
        TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
        TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
        TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_DEFLATE);
        TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, 64);
        std::vector<uint8_t> top_row(W * 3);
        std::vector<uint8_t> bot_row(W * 3);
        for (uint32_t x = 0; x < W; ++x) {
            top_row[x * 3 + 0] = 220; top_row[x * 3 + 1] = 30; top_row[x * 3 + 2] = 40;
            bot_row[x * 3 + 0] = 30;  bot_row[x * 3 + 1] = 40; bot_row[x * 3 + 2] = 220;
        }
        for (uint32_t y = 0; y < H; ++y) {
            assert(TIFFWriteScanline(tif, (y < H / 2 ? top_row.data() : bot_row.data()), y, 0) >= 0);
        }
        TIFFClose(tif);

        // Unscaled decode still rejects >16MP (TileManager handles deep zoom)
        auto full_dec = decode_image(big_tif, 0, 0);
        assert(full_dec.status == DecodeStatus::TOO_LARGE);

        // Scaled thumbnail decode streams strips cleanly in bounded RAM
        auto thumb_dec = decode_image(big_tif, 128, 128);
        assert(thumb_dec && thumb_dec.width == 128 && thumb_dec.height == 128);
        assert(thumb_dec.rgb[(16 * 128 + 64) * 3 + 0] > 200);  // top half red
        assert(thumb_dec.rgb[(112 * 128 + 64) * 3 + 2] > 200); // bottom half blue
    }

    // Streaming bounded-memory thumbnail decode for >32MP uncompressed 24-bit BMP (6000x5500 = 33MP)
    {
        const std::string big_bmp = root + "/huge_raw.bmp";
        const uint32_t W = 6000, H = 5500;
        const uint32_t row_bytes = W * 3;
        const uint32_t img_bytes = row_bytes * H;
        const uint32_t file_bytes = 54 + img_bytes;
        uint8_t hdr[54]{};
        hdr[0] = 'B'; hdr[1] = 'M';
        auto put32 = [&](size_t o, uint32_t v) {
            hdr[o] = uint8_t(v); hdr[o+1] = uint8_t(v>>8); hdr[o+2] = uint8_t(v>>16); hdr[o+3] = uint8_t(v>>24);
        };
        put32(2, file_bytes);
        put32(10, 54);
        put32(14, 40);
        put32(18, W);
        put32(22, H); // bottom-up
        hdr[26] = 1;  // planes
        hdr[28] = 24; // bpp
        put32(34, img_bytes);
        std::ofstream bf(big_bmp, std::ios::binary);
        bf.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
        std::vector<uint8_t> bot_bgr(row_bytes), top_bgr(row_bytes);
        for (uint32_t x = 0; x < W; ++x) {
            bot_bgr[x * 3 + 0] = 220; bot_bgr[x * 3 + 1] = 30;  bot_bgr[x * 3 + 2] = 20;  // BGR = Blue
            top_bgr[x * 3 + 0] = 20;  top_bgr[x * 3 + 1] = 210; top_bgr[x * 3 + 2] = 30;  // BGR = Green
        }
        // Bottom-up BMP: first H/2 rows written are bottom half, last H/2 are top half
        for (uint32_t y = 0; y < H; ++y) {
            const auto& r = (y < H / 2) ? bot_bgr : top_bgr;
            bf.write(reinterpret_cast<const char*>(r.data()), r.size());
        }
        bf.close();

        const auto bp = probe_image(big_bmp);
        assert(bp && bp.width == int(W) && bp.height == int(H) && bp.supports_tiles);
        assert(decode_image(big_bmp, 0, 0).status == DecodeStatus::TOO_LARGE);
        auto bthumb = decode_image(big_bmp, 128, 128);
        assert(bthumb && bthumb.width <= 128 && bthumb.height <= 128);
        assert(bthumb.rgb[(10 * bthumb.width + bthumb.width / 2) * 3 + 1] > 190); // top = Green
        assert(bthumb.rgb[((bthumb.height - 10) * bthumb.width + bthumb.width / 2) * 3 + 2] > 190); // bottom = Blue
    }

    // WebP probe reports supports_tiles=true and scales cleanly
    {
        const std::string webp_path = root + "/sample.webp";
        std::vector<uint8_t> px(320 * 240 * 3, 150);
        uint8_t* enc = nullptr;
        size_t enc_sz = WebPEncodeLosslessRGB(px.data(), 320, 240, 320 * 3, &enc);
        assert(enc && enc_sz > 0);
        std::ofstream wf(webp_path, std::ios::binary);
        wf.write(reinterpret_cast<const char*>(enc), static_cast<std::streamsize>(enc_sz));
        wf.close();
        WebPFree(enc);
        const auto wp = probe_image(webp_path);
        assert(wp && wp.format == ImageFormat::WEBP && wp.width == 320 && wp.height == 240 && wp.supports_tiles);
        auto wdec = decode_image(webp_path, 64, 64);
        assert(wdec && wdec.width == 64 && wdec.height == 48);
    }

#ifdef PICEXPLORE_HAVE_OPENJPEG
    // Standalone JPEG 2000 (.jp2) recognition, probing, wavelet-reduced thumbnail & memory decode
    {
        const std::string jp2_path = root + "/sample.jp2";
        assert(is_image_file(jp2_path));
        const int JW = 400, JH = 300;
        opj_image_cmptparm_t cmpt[3]{};
        for (int c = 0; c < 3; ++c) {
            cmpt[c].dx = 1; cmpt[c].dy = 1; cmpt[c].w = JW; cmpt[c].h = JH; cmpt[c].prec = 8; cmpt[c].sgnd = 0;
        }
        opj_image_t* jimg = opj_image_create(3, cmpt, OPJ_CLRSPC_SRGB);
        assert(jimg != nullptr);
        jimg->x0 = 0; jimg->y0 = 0; jimg->x1 = JW; jimg->y1 = JH;
        for (int y = 0; y < JH; ++y) {
            for (int x = 0; x < JW; ++x) {
                const size_t idx = static_cast<size_t>(y) * JW + x;
                jimg->comps[0].data[idx] = (y < JH / 2) ? 210 : 30;
                jimg->comps[1].data[idx] = 60;
                jimg->comps[2].data[idx] = (y < JH / 2) ? 40 : 210;
            }
        }
        opj_stream_t* st = opj_stream_create_default_file_stream(jp2_path.c_str(), OPJ_FALSE);
        opj_codec_t* enc = opj_create_compress(OPJ_CODEC_JP2);
        opj_cparameters_t cp{};
        opj_set_default_encoder_parameters(&cp);
        cp.numresolution = 4;
        assert(opj_setup_encoder(enc, &cp, jimg));
        assert(opj_start_compress(enc, jimg, st));
        assert(opj_encode(enc, st));
        assert(opj_end_compress(enc, st));
        opj_destroy_codec(enc);
        opj_stream_destroy(st);
        opj_image_destroy(jimg);

        const auto jp = probe_image(jp2_path);
        assert(jp && jp.format == ImageFormat::JP2 && jp.width == JW && jp.height == JH && jp.supports_tiles);
        auto jdec = decode_image(jp2_path, 100, 100);
        assert(jdec && jdec.width == 100 && jdec.height == 75);
        assert(jdec.rgb[(10 * 100 + 50) * 3 + 0] > 180);
        assert(jdec.rgb[(65 * 100 + 50) * 3 + 2] > 180);

        std::vector<uint8_t> jbytes;
        std::string jhash;
        assert(read_and_hash_image_bytes(jp2_path, jbytes, jhash));
        auto jmdec = decode_image_memory(jbytes.data(), jbytes.size(), "", 100, 100);
        assert(jmdec && jmdec.width == 100 && jmdec.height == 75);
    }
#endif
    moodycamel::ConcurrentQueue<UpdateEvent> queue;
    {
        FullResLoader loader(queue, 4);
        loader.request(17, root + "/bad.jpg", 3, 9);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        bool failed = false;
        while (std::chrono::steady_clock::now() < deadline && !failed) {
            UpdateEvent event;
            if (queue.try_dequeue(event)) {
                assert(event.type == UpdateEvent::Type::FULL_RES_FAILED);
                assert(event.job.image_id == 17 && event.job.revision == 3 && event.job.request == 9);
                assert(!event.message.empty()); failed = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(failed);
        loader.request(18, root + "/pixels.jpg", 3, 10);
        loader.cancel();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        UpdateEvent event;
        assert(!queue.try_dequeue(event));
    }
    fs::remove_all(root);
}
