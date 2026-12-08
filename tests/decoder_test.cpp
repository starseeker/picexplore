#include "platform.h"
#include "utils.h"
#include <tiffio.h>
#include <png.h>
#include <jpeglib.h>
#include <webp/encode.h>
#ifdef PICEXPLORE_HAVE_LCMS2
#include <lcms2.h>
#endif
#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif
#ifdef PICEXPLORE_HAVE_AVIF
#include <avif/avif.h>
#endif
#ifdef PICEXPLORE_HAVE_JXL
#include <jxl/encode.h>
#endif
#ifdef PICEXPLORE_HAVE_HEIF
#include <libheif/heif.h>
#endif
#include "gui/full_res_loader.h"
#include "gui/thumbnail_pipeline.h"
#include "stb_image_write.h"
#include <cassert>
#include <cstring>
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

    // Zero-dep stb_image formats: GIF, PPM/PGM, PSD, HDR
    {
        // Minimal valid 2x2 GIF89a (top row red 230,20,20; bottom row blue 20,20,230)
        const std::string gif_path = root + "/sample.gif";
        assert(is_image_file(gif_path));
        const std::vector<uint8_t> gif_bytes = {
            'G','I','F','8','9','a',
            2, 0, 2, 0, 0x80, 0, 0,
            230, 20, 20, 20, 20, 230,
            0x2C, 0, 0, 0, 0, 2, 0, 2, 0, 0,
            3, 3, 0x08, 0x10, 0x91, 0x00,
            0x3B
        };
        write(gif_path, gif_bytes);
        const auto gp = probe_image(gif_path);
        assert(gp && gp.format == ImageFormat::OTHER && gp.width == 2 && gp.height == 2);
        auto gd = decode_image(gif_path);
        assert(gd && gd.width == 2 && gd.height == 2);
        assert(gd.rgb[0] == 230 && gd.rgb[2] == 20);
        assert(gd.rgb[2 * 3 + 0] == 20 && gd.rgb[2 * 3 + 2] == 230);
        auto gmd = decode_image_memory(gif_bytes.data(), gif_bytes.size(), "gif");
        assert(gmd && gmd.width == 2 && gmd.height == 2 && gmd.rgb[0] == 230);

        // Binary PPM (P6) and PGM (P5)
        const std::string ppm_path = root + "/sample.ppm";
        const std::string pgm_path = root + "/sample.pgm";
        assert(is_image_file(ppm_path) && is_image_file(pgm_path) && is_image_file(root + "/x.pnm"));
        {
            std::string hdr = "P6\n16 12\n255\n";
            std::vector<uint8_t> ppm(hdr.begin(), hdr.end());
            for (int y = 0; y < 12; ++y) {
                for (int x = 0; x < 16; ++x) {
                    ppm.push_back(y < 6 ? 210 : 30);
                    ppm.push_back(50);
                    ppm.push_back(y < 6 ? 30 : 210);
                }
            }
            write(ppm_path, ppm);
            const auto pp = probe_image(ppm_path);
            assert(pp && pp.width == 16 && pp.height == 12);
            auto pd = decode_image(ppm_path);
            assert(pd && pd.width == 16 && pd.height == 12);
            assert(pd.rgb[0] == 210 && pd.rgb[(11 * 16) * 3 + 2] == 210);
            auto pmd = decode_image_memory(ppm.data(), ppm.size(), "ppm");
            assert(pmd && pmd.width == 16 && pmd.height == 12);
        }
        {
            std::string hdr = "P5\n16 12\n255\n";
            std::vector<uint8_t> pgm(hdr.begin(), hdr.end());
            pgm.insert(pgm.end(), 16 * 12, 180);
            write(pgm_path, pgm);
            const auto pp = probe_image(pgm_path);
            assert(pp && pp.width == 16 && pp.height == 12);
            auto pd = decode_image(pgm_path);
            assert(pd && pd.width == 16 && pd.height == 12 && pd.rgb[0] == 180);
        }

        // Minimal valid 16x12 uncompressed 8-bit RGB PSD (8BPS)
        const std::string psd_path = root + "/sample.psd";
        assert(is_image_file(psd_path));
        {
            std::vector<uint8_t> psd = {
                '8','B','P','S',
                0, 1,                   // version 1
                0, 0, 0, 0, 0, 0,       // reserved
                0, 3,                   // 3 channels (RGB)
                0, 0, 0, 12,            // height = 12
                0, 0, 0, 16,            // width = 16
                0, 8,                   // depth = 8
                0, 3,                   // color mode = RGB
                0, 0, 0, 0,             // color mode data len
                0, 0, 0, 0,             // image resources len
                0, 0, 0, 0,             // layer/mask len
                0, 0                    // compression = raw
            };
            // Planar R, G, B (top half red, bottom half blue)
            for (int y = 0; y < 12; ++y)
                for (int x = 0; x < 16; ++x) psd.push_back(y < 6 ? 220 : 25);
            for (int y = 0; y < 12; ++y)
                for (int x = 0; x < 16; ++x) psd.push_back(40);
            for (int y = 0; y < 12; ++y)
                for (int x = 0; x < 16; ++x) psd.push_back(y < 6 ? 25 : 220);
            write(psd_path, psd);
            const auto psdp = probe_image(psd_path);
            assert(psdp && psdp.width == 16 && psdp.height == 12);
            auto psdd = decode_image(psd_path);
            assert(psdd && psdd.width == 16 && psdd.height == 12);
            assert(psdd.rgb[0] == 220 && psdd.rgb[(11 * 16) * 3 + 2] == 220);
            auto psdmd = decode_image_memory(psd.data(), psd.size(), "psd");
            assert(psdmd && psdmd.width == 16 && psdmd.height == 12);
        }

        // Radiance HDR (.hdr) via stb_image_write
        const std::string hdr_path = root + "/sample.hdr";
        assert(is_image_file(hdr_path));
        {
            std::vector<float> hdr_px(16 * 12 * 3, 0.5f);
            assert(stbi_write_hdr(hdr_path.c_str(), 16, 12, 3, hdr_px.data()));
            const auto hp = probe_image(hdr_path);
            assert(hp && hp.width == 16 && hp.height == 12);
            auto hd = decode_image(hdr_path);
            assert(hd && hd.width == 16 && hd.height == 12 && hd.rgb[0] > 100);
        }
    }

#ifdef PICEXPLORE_HAVE_AVIF
    // Optional AVIF (.avif) recognition, probing, file/memory decode & scaling
    {
        const std::string avif_path = root + "/sample.avif";
        assert(is_image_file(avif_path));
        if (avifCodecName(AVIF_CODEC_CHOICE_AUTO, AVIF_CODEC_FLAG_CAN_ENCODE) != nullptr) {
            const uint32_t AW = 64, AH = 48;
            avifImage* img = avifImageCreate(AW, AH, 8, AVIF_PIXEL_FORMAT_YUV444);
            assert(img != nullptr);
            avifRGBImage rgb;
            avifRGBImageSetDefaults(&rgb, img);
            rgb.format = AVIF_RGB_FORMAT_RGB;
            rgb.depth = 8;
            std::vector<uint8_t> px(AW * AH * 3);
            for (uint32_t y = 0; y < AH; ++y) {
                for (uint32_t x = 0; x < AW; ++x) {
                    const size_t i = (size_t(y) * AW + x) * 3;
                    px[i + 0] = (y < AH / 2) ? 220 : 30;
                    px[i + 1] = 40;
                    px[i + 2] = (y < AH / 2) ? 30 : 220;
                }
            }
            rgb.pixels = px.data();
            rgb.rowBytes = AW * 3;
            assert(avifImageRGBToYUV(img, &rgb) == AVIF_RESULT_OK);

            avifEncoder* enc = avifEncoderCreate();
            assert(enc != nullptr);
            enc->speed = AVIF_SPEED_FASTEST;
            avifRWData out = AVIF_DATA_EMPTY;
            assert(avifEncoderWrite(enc, img, &out) == AVIF_RESULT_OK);
            avifEncoderDestroy(enc);
            avifImageDestroy(img);

            write(avif_path, std::vector<uint8_t>(out.data, out.data + out.size));
            const auto ap = probe_image(avif_path);
            assert(ap && ap.format == ImageFormat::AVIF && ap.width == int(AW) && ap.height == int(AH));
            auto ad = decode_image(avif_path);
            assert(ad && ad.width == int(AW) && ad.height == int(AH));
            assert(ad.rgb[(8 * AW + 32) * 3 + 0] > 180);
            assert(ad.rgb[(40 * AW + 32) * 3 + 2] > 180);
            auto amd = decode_image_memory(out.data, out.size, "avif", 32, 32);
            assert(amd && amd.width == 32 && amd.height == 24);
            avifRWDataFree(&out);
        }
    }
#endif

#ifdef PICEXPLORE_HAVE_JXL
    // Optional JPEG XL (.jxl) recognition, probing, file/memory decode & scaling
    {
        const std::string jxl_path = root + "/sample.jxl";
        assert(is_image_file(jxl_path));
        const uint32_t JW = 64, JH = 48;
        std::vector<uint8_t> px(JW * JH * 3);
        for (uint32_t y = 0; y < JH; ++y) {
            for (uint32_t x = 0; x < JW; ++x) {
                const size_t i = (size_t(y) * JW + x) * 3;
                px[i + 0] = (y < JH / 2) ? 220 : 30;
                px[i + 1] = 40;
                px[i + 2] = (y < JH / 2) ? 30 : 220;
            }
        }
        JxlEncoder* enc = JxlEncoderCreate(nullptr);
        assert(enc != nullptr);
        JxlBasicInfo info;
        JxlEncoderInitBasicInfo(&info);
        info.xsize = JW;
        info.ysize = JH;
        info.bits_per_sample = 8;
        info.uses_original_profile = JXL_TRUE;
        assert(JxlEncoderSetBasicInfo(enc, &info) == JXL_ENC_SUCCESS);
        JxlColorEncoding color;
        JxlColorEncodingSetToSRGB(&color, JXL_FALSE);
        assert(JxlEncoderSetColorEncoding(enc, &color) == JXL_ENC_SUCCESS);
        JxlEncoderFrameSettings* fs_opts = JxlEncoderFrameSettingsCreate(enc, nullptr);
        assert(JxlEncoderSetFrameLossless(fs_opts, JXL_TRUE) == JXL_ENC_SUCCESS);
        JxlPixelFormat fmt{3, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
        assert(JxlEncoderAddImageFrame(fs_opts, &fmt, px.data(), px.size()) == JXL_ENC_SUCCESS);
        JxlEncoderCloseInput(enc);
        std::vector<uint8_t> jxl_bytes(4096);
        uint8_t* next_out = jxl_bytes.data();
        size_t avail_out = jxl_bytes.size();
        JxlEncoderStatus st = JXL_ENC_NEED_MORE_OUTPUT;
        while (st == JXL_ENC_NEED_MORE_OUTPUT) {
            st = JxlEncoderProcessOutput(enc, &next_out, &avail_out);
            if (st == JXL_ENC_NEED_MORE_OUTPUT) {
                const size_t off = static_cast<size_t>(next_out - jxl_bytes.data());
                jxl_bytes.resize(jxl_bytes.size() * 2);
                next_out = jxl_bytes.data() + off;
                avail_out = jxl_bytes.size() - off;
            }
        }
        assert(st == JXL_ENC_SUCCESS);
        jxl_bytes.resize(static_cast<size_t>(next_out - jxl_bytes.data()));
        JxlEncoderDestroy(enc);

        write(jxl_path, jxl_bytes);
        const auto jp = probe_image(jxl_path);
        assert(jp && jp.format == ImageFormat::JXL && jp.width == int(JW) && jp.height == int(JH));
        auto jd = decode_image(jxl_path);
        assert(jd && jd.width == int(JW) && jd.height == int(JH));
        assert(jd.rgb[(8 * JW + 32) * 3 + 0] > 200);
        assert(jd.rgb[(40 * JW + 32) * 3 + 2] > 200);
        auto jmd = decode_image_memory(jxl_bytes.data(), jxl_bytes.size(), "jxl", 32, 32);
        assert(jmd && jmd.width == 32 && jmd.height == 24);
    }
#endif

#ifdef PICEXPLORE_HAVE_HEIF
    // Optional shared-libheif (.heic/.heif/.hif) recognition, probing, file/memory decode
    {
        const std::string heic_path = root + "/sample.heic";
        assert(is_image_file(heic_path) && is_image_file(root + "/x.heif") && is_image_file(root + "/x.hif"));
        heif_context* ctx = heif_context_alloc();
        heif_encoder* enc = nullptr;
        heif_error err = heif_context_get_encoder_for_format(ctx, heif_compression_HEVC, &enc);
        if (err.code == heif_error_Ok && enc != nullptr) {
            const int HW = 64, HH = 48;
            heif_image* himg = nullptr;
            assert(heif_image_create(HW, HH, heif_colorspace_RGB, heif_chroma_interleaved_RGB, &himg).code == heif_error_Ok);
            assert(heif_image_add_plane(himg, heif_channel_interleaved, HW, HH, 8).code == heif_error_Ok);
            size_t stride = 0;
            uint8_t* dst = heif_image_get_plane2(himg, heif_channel_interleaved, &stride);
            assert(dst != nullptr);
            for (int y = 0; y < HH; ++y) {
                uint8_t* row = dst + size_t(y) * stride;
                for (int x = 0; x < HW; ++x) {
                    row[x * 3 + 0] = (y < HH / 2) ? 220 : 30;
                    row[x * 3 + 1] = 40;
                    row[x * 3 + 2] = (y < HH / 2) ? 30 : 220;
                }
            }
            assert(heif_context_encode_image(ctx, himg, enc, nullptr, nullptr).code == heif_error_Ok);
            assert(heif_context_write_to_file(ctx, heic_path.c_str()).code == heif_error_Ok);
            heif_image_release(himg);
            heif_encoder_release(enc);

            const auto hp = probe_image(heic_path);
            assert(hp && hp.format == ImageFormat::HEIF && hp.width == HW && hp.height == HH);
            auto hd = decode_image(heic_path);
            assert(hd && hd.width == HW && hd.height == HH);
            assert(hd.rgb[(8 * HW + 32) * 3 + 0] > 180);
            assert(hd.rgb[(40 * HW + 32) * 3 + 2] > 180);

            std::vector<uint8_t> hbytes;
            std::string hhash;
            assert(read_and_hash_image_bytes(heic_path, hbytes, hhash));
            auto hmd = decode_image_memory(hbytes.data(), hbytes.size(), "heic", 32, 32);
            assert(hmd && hmd.width == 32 && hmd.height == 24);
        }
        heif_context_free(ctx);
    }
#endif
    // Camera RAW embedded JPEG preview extraction (.dng TIFF/SubIFD, .raf Fuji, .cr3 Canon ISO BMFF)
    {
        auto wr_le16 = [](std::vector<uint8_t>& v, size_t off, uint16_t x) {
            v[off] = uint8_t(x & 0xFF);
            v[off + 1] = uint8_t((x >> 8) & 0xFF);
        };
        auto wr_le32 = [](std::vector<uint8_t>& v, size_t off, uint32_t x) {
            v[off] = uint8_t(x & 0xFF);
            v[off + 1] = uint8_t((x >> 8) & 0xFF);
            v[off + 2] = uint8_t((x >> 16) & 0xFF);
            v[off + 3] = uint8_t((x >> 24) & 0xFF);
        };
        auto wr_be32 = [](std::vector<uint8_t>& v, size_t off, uint32_t x) {
            v[off] = uint8_t((x >> 24) & 0xFF);
            v[off + 1] = uint8_t((x >> 16) & 0xFF);
            v[off + 2] = uint8_t((x >> 8) & 0xFF);
            v[off + 3] = uint8_t(x & 0xFF);
        };

        // Small green 16x16 thumbnail JPEG + larger red/blue 80x40 preview JPEG
        std::vector<uint8_t> small_rgb(16 * 16 * 3, 0);
        for (size_t i = 0; i < 16 * 16; ++i) small_rgb[i * 3 + 1] = 220;
        auto small_jpg = encode_jpeg(small_rgb.data(), 16, 16, 85);

        std::vector<uint8_t> big_rgb(80 * 40 * 3, 0);
        for (int y = 0; y < 40; ++y) {
            for (int x = 0; x < 80; ++x) {
                big_rgb[(y * 80 + x) * 3 + 0] = (x < 40) ? 230 : 20;
                big_rgb[(y * 80 + x) * 3 + 1] = 30;
                big_rgb[(y * 80 + x) * 3 + 2] = (x < 40) ? 20 : 230;
            }
        }
        auto big_jpg = encode_jpeg(big_rgb.data(), 80, 40, 92);
        assert(big_jpg.size() > small_jpg.size());

        // 1) Synthetic TIFF/IFD .dng with IFD0 (Orientation=6, small thumbnail, SubIFDs -> sub_ifd with big preview)
        const std::string dng_path = root + "/sample.dng";
        {
            const uint32_t ifd0_off = 8;
            // IFD0: 4 entries (Orientation, JPEGInterchangeFormat, JPEGInterchangeFormatLength, SubIFDs) = 2 + 48 + 4 = 54 bytes
            const uint32_t sub_off = ifd0_off + 54;
            // SubIFD: 2 entries (StripOffsets, StripByteCounts) = 2 + 24 + 4 = 30 bytes
            const uint32_t small_off = sub_off + 30;
            const uint32_t big_off = small_off + static_cast<uint32_t>(small_jpg.size());
            std::vector<uint8_t> dng(big_off + big_jpg.size(), 0);
            dng[0] = 'I'; dng[1] = 'I'; wr_le16(dng, 2, 42); wr_le32(dng, 4, ifd0_off);
            wr_le16(dng, ifd0_off, 4);
            // Entry 0: Orientation (0x0112), SHORT (3), count 1, val 6 (90 CW)
            size_t e = ifd0_off + 2;
            wr_le16(dng, e, 0x0112); wr_le16(dng, e + 2, 3); wr_le32(dng, e + 4, 1); wr_le16(dng, e + 8, 6);
            // Entry 1: SubIFDs (0x014A), LONG (4), count 1, val sub_off
            e += 12;
            wr_le16(dng, e, 0x014A); wr_le16(dng, e + 2, 4); wr_le32(dng, e + 4, 1); wr_le32(dng, e + 8, sub_off);
            // Entry 2: JPEGInterchangeFormat (0x0201), LONG (4), count 1, val small_off
            e += 12;
            wr_le16(dng, e, 0x0201); wr_le16(dng, e + 2, 4); wr_le32(dng, e + 4, 1); wr_le32(dng, e + 8, small_off);
            // Entry 3: JPEGInterchangeFormatLength (0x0202), LONG (4), count 1, val small_jpg.size()
            e += 12;
            wr_le16(dng, e, 0x0202); wr_le16(dng, e + 2, 4); wr_le32(dng, e + 4, 1);
            wr_le32(dng, e + 8, static_cast<uint32_t>(small_jpg.size()));

            wr_le16(dng, sub_off, 2);
            size_t se = sub_off + 2;
            wr_le16(dng, se, 0x0111); wr_le16(dng, se + 2, 4); wr_le32(dng, se + 4, 1); wr_le32(dng, se + 8, big_off);
            se += 12;
            wr_le16(dng, se, 0x0117); wr_le16(dng, se + 2, 4); wr_le32(dng, se + 4, 1);
            wr_le32(dng, se + 8, static_cast<uint32_t>(big_jpg.size()));

            std::copy(small_jpg.begin(), small_jpg.end(), dng.begin() + small_off);
            std::copy(big_jpg.begin(), big_jpg.end(), dng.begin() + big_off);

            write(dng_path, dng);
            assert(is_image_file(dng_path));

            const auto dp = probe_image(dng_path);
            assert(dp && dp.format == ImageFormat::RAW && dp.orientation == 6 && dp.width == 40 && dp.height == 80);
            auto dd = decode_image(dng_path);
            assert(dd && dd.width == 40 && dd.height == 80);
            // After 90 CW rotation, left red half becomes top red half
            assert(dd.rgb[(10 * 40 + 20) * 3 + 0] > 180);
            assert(dd.rgb[(70 * 40 + 20) * 3 + 2] > 180);

            auto dmd = decode_image_memory(dng.data(), dng.size(), "dng", 40, 40);
            assert(dmd && dmd.width == 20 && dmd.height == 40);
        }

        // 2) Synthetic Fujifilm .raf
        const std::string raf_path = root + "/sample.raf";
        {
            const uint32_t jpg_off = 0xA0;
            std::vector<uint8_t> raf(jpg_off + big_jpg.size(), 0);
            std::memcpy(raf.data(), "FUJIFILMCCD-RAW ", 16);
            wr_be32(raf, 0x54, jpg_off);
            wr_be32(raf, 0x58, static_cast<uint32_t>(big_jpg.size()));
            std::copy(big_jpg.begin(), big_jpg.end(), raf.begin() + jpg_off);

            write(raf_path, raf);
            assert(is_image_file(raf_path));

            const auto rp = probe_image(raf_path);
            assert(rp && rp.format == ImageFormat::RAW && rp.width == 80 && rp.height == 40);
            auto rd = decode_image(raf_path);
            assert(rd && rd.width == 80 && rd.height == 40);
            assert(rd.rgb[(20 * 80 + 10) * 3 + 0] > 180);
            assert(rd.rgb[(20 * 80 + 70) * 3 + 2] > 180);
        }

        // 3) Synthetic Canon .cr3 (ftyp crx  + moov -> uuid(Canon) -> PRVW)
        const std::string cr3_path = root + "/sample.cr3";
        {
            const uint8_t canon_uuid[16] = {
                0x85, 0xC0, 0xB6, 0x87, 0x82, 0x0F, 0x11, 0xE0,
                0x81, 0x11, 0xF4, 0xCE, 0x46, 0x2B, 0x6A, 0x48
            };
            // PRVW box: 8 hdr + 16 PRVW meta (incl 4-byte jpeg size) + big_jpg
            const uint32_t prvw_sz = 8 + 16 + static_cast<uint32_t>(big_jpg.size());
            const uint32_t uuid_sz = 8 + 16 + prvw_sz;
            const uint32_t moov_sz = 8 + uuid_sz;
            const uint32_t ftyp_sz = 16;
            std::vector<uint8_t> cr3(ftyp_sz + moov_sz, 0);
            size_t p = 0;
            wr_be32(cr3, p, ftyp_sz); std::memcpy(cr3.data() + p + 4, "ftypcrx ", 8); p += ftyp_sz;
            wr_be32(cr3, p, moov_sz); std::memcpy(cr3.data() + p + 4, "moov", 4); p += 8;
            wr_be32(cr3, p, uuid_sz); std::memcpy(cr3.data() + p + 4, "uuid", 4);
            std::memcpy(cr3.data() + p + 8, canon_uuid, 16); p += 24;
            wr_be32(cr3, p, prvw_sz); std::memcpy(cr3.data() + p + 4, "PRVW", 4);
            wr_be32(cr3, p + 8 + 12, static_cast<uint32_t>(big_jpg.size()));
            std::copy(big_jpg.begin(), big_jpg.end(), cr3.begin() + static_cast<std::ptrdiff_t>(p + 24));

            write(cr3_path, cr3);
            assert(is_image_file(cr3_path));

            const auto cp = probe_image(cr3_path);
            assert(cp && cp.format == ImageFormat::RAW && cp.width == 80 && cp.height == 40);
            auto cd = decode_image(cr3_path, 40, 40);
            assert(cd && cd.width == 40 && cd.height == 20);
        }
    }
    // SVG vector probing and rasterization via NanoSVG
    {
        const std::string svg_path = root + "/vector.svg";
        const std::string svg_xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"200\" height=\"100\" viewBox=\"0 0 200 100\">\n"
            "  <rect x=\"0\" y=\"0\" width=\"100\" height=\"100\" fill=\"#e61919\"/>\n"
            "  <rect x=\"100\" y=\"0\" width=\"100\" height=\"100\" fill=\"#193ce6\"/>\n"
            "</svg>\n";
        {
            std::ofstream out(svg_path, std::ios::binary);
            out << svg_xml;
        }
        assert(is_image_file(svg_path));
        const auto sp = probe_image(svg_path);
        assert(sp && sp.format == ImageFormat::SVG && sp.width == 200 && sp.height == 100);
        auto sd = decode_image(svg_path);
        assert(sd && sd.width == 200 && sd.height == 100);
        assert(sd.rgb[(50 * 200 + 30) * 3 + 0] > 200 && sd.rgb[(50 * 200 + 30) * 3 + 2] < 50);
        assert(sd.rgb[(50 * 200 + 170) * 3 + 2] > 200 && sd.rgb[(50 * 200 + 170) * 3 + 0] < 50);

        auto sd_small = decode_image(svg_path, 100, 100);
        assert(sd_small && sd_small.width == 100 && sd_small.height == 50);

        auto sd_mem = decode_image_memory(reinterpret_cast<const uint8_t*>(svg_xml.data()),
                                          svg_xml.size(), "svg", 400, 400);
        assert(sd_mem && sd_mem.width == 400 && sd_mem.height == 200);

        // NanoSVG CVE & GitHub security regression PoCs (must not crash, hang, OOB, or UB)
        const std::vector<std::string> malicious_svgs = {
            // CVE-2019-1000032 / CVE-2019-1010258 (#136): long % sequence & huge float in rgb()
            "<svg width=\"16\" height=\"16\"><circle cx=\"8\" cy=\"8\" r=\"8\" fill=\"rgb(0%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%)\"/></svg>",
            "<svg width=\"16\" height=\"16\"><rect width=\"16\" height=\"16\" fill=\"rgb(1e38%, -50%, 999%)\"/></svg>",
            // #288 / #295 / #300: style body without trailing ';' (1-byte heap OOB read)
            "<svg width=\"16\" height=\"16\"><style>.285713{ fill:#f00</style><path class=\"285713\" d=\"M0 0 L16 0 L16 16 Z\"/></svg>",
            "<style>.285713{ <path class=\"285713>",
            // #296: CSS class self-reference unbounded recursion / stack overflow
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\"><style>.a{class:a;}</style><rect class=\"a\" width=\"16\" height=\"16\"/></svg>",
            // #290: stroke-dasharray DoS hang with huge coordinate
            "<svg width=\"16\" height=\"16\"><polyline points=\"0,0 99999999,0\" fill=\"none\" stroke=\"#000\" stroke-width=\"1\" stroke-dasharray=\"2 1\"/></svg>",
            // CVE-2026-88367: huge stroke-width in nsvg__curveDivs
            "<svg width=\"16\" height=\"16\"><line x1=\"0\" y1=\"0\" x2=\"16\" y2=\"16\" stroke=\"#000\" stroke-width=\"1e30\"/></svg>",
            // CVE-2026-88368 (#292): huge coordinates causing fixed-point overflow in nsvg__addActive
            "<svg width=\"16\" height=\"16\"><polygon points=\"0,0 1e20,1e20 0,1e20\" fill=\"#f00\"/></svg>",
            // #183 / #294 / #285: huge/Inf radii in nsvg__pathArcTo
            "<svg width=\"20\" height=\"20\"><path d=\"M0,0 A8,1e38 0 1,1 0,0.2 Z\" fill=\"#0f0\"/></svg>",
            // #187 / #303: incomplete transform args & singular matrix inverse
            "<svg width=\"20\" height=\"20\"><rect transform=\"scale() translate() rotate(45,10) matrix(1,2) scale(0,0)\" width=\"10\" height=\"10\" fill=\"#00f\"/></svg>",
            // #161: path starting with coordinates without M command
            "<svg width=\"20\" height=\"20\"><path d=\"284 123.59 -89.648 124.55 C-90 125 -139 113 -149 131 z\"/></svg>",
            // Empty xlink:href="" gradient + 0-stop gradient
            "<svg width=\"20\" height=\"20\"><defs><linearGradient id=\"g\" xlink:href=\"\"/></defs><rect width=\"20\" height=\"20\" fill=\"url(#g)\"/></svg>",
        };
        auto t0 = std::chrono::steady_clock::now();
        for (const auto& s : malicious_svgs) {
            (void)probe_image_memory(reinterpret_cast<const uint8_t*>(s.data()), s.size(), "svg");
            (void)decode_image_memory(reinterpret_cast<const uint8_t*>(s.data()), s.size(), "svg", 32, 32);
        }
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        assert(elapsed_ms < 2000); // Must not hang on #290 dasharray DoS!

        // #304: <mask> contents must NOT be painted as visible shapes over real content
        const std::string mask_svg =
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"20\" height=\"20\">"
            "<rect x=\"0\" y=\"0\" width=\"20\" height=\"20\" fill=\"#0000ff\"/>"
            "<mask id=\"m\"><rect x=\"0\" y=\"0\" width=\"20\" height=\"20\" fill=\"#ff0000\"/></mask>"
            "</svg>";
        auto md = decode_image_memory(reinterpret_cast<const uint8_t*>(mask_svg.data()),
                                      mask_svg.size(), "svg");
        assert(md && md.width == 20 && md.height == 20);
        const size_t mid = (10 * 20 + 10) * 3;
        assert(md.rgb[mid + 2] > 200 && md.rgb[mid + 0] < 30); // Must remain blue, not masked red!
    }
    // stb_image #2070 (top-down negative-height BMP) and stb_image_write #2067 (fwrite/fclose error)
    {
        // 8x4 top-down 24-bit BMP (biHeight = -4): top row red, bottom row blue
        std::vector<uint8_t> td_bmp(54 + 8 * 4 * 3, 0);
        td_bmp[0] = 'B'; td_bmp[1] = 'M';
        uint32_t fsz = static_cast<uint32_t>(td_bmp.size());
        uint32_t off = 54, dib = 40, bw = 8;
        int32_t bh = -4;
        uint16_t planes = 1, bpp = 24;
        std::memcpy(td_bmp.data() + 2, &fsz, 4);
        std::memcpy(td_bmp.data() + 10, &off, 4);
        std::memcpy(td_bmp.data() + 14, &dib, 4);
        std::memcpy(td_bmp.data() + 18, &bw, 4);
        std::memcpy(td_bmp.data() + 22, &bh, 4);
        std::memcpy(td_bmp.data() + 26, &planes, 2);
        std::memcpy(td_bmp.data() + 28, &bpp, 2);
        for (int x = 0; x < 8; ++x) {
            td_bmp[54 + x * 3 + 2] = 240;             // row 0 BGR -> Red
            td_bmp[54 + (3 * 8 + x) * 3 + 0] = 240;   // row 3 BGR -> Blue
        }
        auto td = decode_image_memory(td_bmp.data(), td_bmp.size(), "bmp");
        assert(td && td.width == 8 && td.height == 4);
        assert(td.rgb[0] == 240 && td.rgb[2] == 0);
        assert(td.rgb[(3 * 8) * 3 + 2] == 240 && td.rgb[(3 * 8) * 3 + 0] == 0);

        if (fs::exists("/dev/full")) {
            std::vector<uint8_t> px(16 * 16 * 3, 128);
            assert(stbi_write_png("/dev/full", 16, 16, 3, px.data(), 16 * 3) == 0);
        }
    }
    // Multi-page TIFF expansion + reduced-resolution IFD skipping + distinct page hashes
    {
        const std::string mtif_path = root + "/multi.tif";
        TIFF* tif = TIFFOpen(mtif_path.c_str(), "w");
        assert(tif != nullptr);
        struct PageSpec { uint32_t w, h; uint8_t r, g, b; uint32_t subfiletype; };
        const PageSpec pages[4] = {
            {80, 40, 220, 20, 20, 0},
            {20, 10, 128, 128, 128, FILETYPE_REDUCEDIMAGE}, // should be skipped as reduced-res pyramid
            {60, 90, 20, 210, 20, 0},
            {100, 50, 20, 20, 230, 0},
        };
        for (int p = 0; p < 4; ++p) {
            TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, pages[p].w);
            TIFFSetField(tif, TIFFTAG_IMAGELENGTH, pages[p].h);
            TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
            TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, pages[p].h);
            if (pages[p].subfiletype != 0) {
                TIFFSetField(tif, TIFFTAG_SUBFILETYPE, pages[p].subfiletype);
            }
            std::vector<uint8_t> row(pages[p].w * 3);
            for (uint32_t x = 0; x < pages[p].w; ++x) {
                row[x * 3 + 0] = pages[p].r;
                row[x * 3 + 1] = pages[p].g;
                row[x * 3 + 2] = pages[p].b;
            }
            for (uint32_t y = 0; y < pages[p].h; ++y) {
                assert(TIFFWriteScanline(tif, row.data(), y, 0) >= 0);
            }
            assert(TIFFWriteDirectory(tif) == 1);
        }
        TIFFClose(tif);

        assert(count_tiff_pages(mtif_path) == 3);
        const std::string p1 = make_virtual_tiff_path(mtif_path, 1);
        const std::string p2 = make_virtual_tiff_path(mtif_path, 2);
        const std::string p3 = make_virtual_tiff_path(mtif_path, 3);
        const auto vp2 = parse_virtual_image_path(p2);
        assert(vp2.is_virtual && vp2.kind == ContainerKind::MultiTiff && vp2.page == 2 && vp2.container_path == mtif_path);

        const auto pr1 = probe_image(p1), pr2 = probe_image(p2), pr3 = probe_image(p3);
        assert(pr1 && pr1.format == ImageFormat::TIFF && pr1.width == 80 && pr1.height == 40);
        assert(pr2 && pr2.format == ImageFormat::TIFF && pr2.width == 60 && pr2.height == 90);
        assert(pr3 && pr3.format == ImageFormat::TIFF && pr3.width == 100 && pr3.height == 50);

        const auto d1 = decode_image(p1);
        const auto d2 = decode_image(p2);
        const auto d3 = decode_image(p3, 50, 50);
        assert(d1 && d1.width == 80 && d1.height == 40 && d1.rgb[0] == 220 && d1.rgb[1] == 20 && d1.rgb[2] == 20);
        assert(d2 && d2.width == 60 && d2.height == 90 && d2.rgb[0] == 20 && d2.rgb[1] == 210 && d2.rgb[2] == 20);
        assert(d3 && d3.width == 50 && d3.height == 25 && d3.rgb[0] == 20 && d3.rgb[1] == 20 && d3.rgb[2] == 230);

        std::string h1, h2, h3;
        assert(compute_file_hash(p1, h1) && compute_file_hash(p2, h2) && compute_file_hash(p3, h3));
        assert(!h1.empty() && h1 != h2 && h2 != h3 && h1 != h3);
    }
#ifdef PICEXPLORE_HAVE_LCMS2
    // ICC color management verification (custom R<->B swapped sRGB-primaries ICC profile in PNG, TIFF, JPEG)
    {
        cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
        // Swap Red (0.64, 0.33) and Blue (0.15, 0.06) primaries so pure Red input maps to pure Blue in sRGB
        cmsCIExyYTRIPLE swapped_primaries = {
            {0.1500, 0.0600, 1.0}, // R primary -> sRGB Blue
            {0.3000, 0.6000, 1.0}, // G primary -> sRGB Green
            {0.6400, 0.3300, 1.0}  // B primary -> sRGB Red
        };
        cmsToneCurve* gamma = cmsBuildGamma(nullptr, 2.2);
        cmsToneCurve* curves[3] = {gamma, gamma, gamma};
        cmsHPROFILE swapped = cmsCreateRGBProfile(&d65, &swapped_primaries, curves);
        cmsFreeToneCurve(gamma);
        assert(swapped != nullptr);

        cmsUInt32Number icc_len = 0;
        assert(cmsSaveProfileToMem(swapped, nullptr, &icc_len) && icc_len >= 128);
        std::vector<uint8_t> icc_bytes(icc_len);
        assert(cmsSaveProfileToMem(swapped, icc_bytes.data(), &icc_len));
        cmsCloseProfile(swapped);

        const int IW = 32, IH = 32;
        std::vector<uint8_t> red_rgb(IW * IH * 3);
        for (size_t i = 0; i < size_t(IW) * IH; ++i) {
            red_rgb[i * 3 + 0] = 240;
            red_rgb[i * 3 + 1] = 10;
            red_rgb[i * 3 + 2] = 10;
        }

        // 1) PNG with iCCP
        const std::string icc_png = root + "/icc_swapped.png";
        {
            FILE* fp = fopen(icc_png.c_str(), "wb");
            assert(fp != nullptr);
            png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
            png_infop info = png_create_info_struct(png);
            assert(png && info);
            png_init_io(png, fp);
            png_set_IHDR(png, info, IW, IH, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                         PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
            png_set_iCCP(png, info, "SwappedRB", PNG_COMPRESSION_TYPE_BASE,
                         icc_bytes.data(), static_cast<png_uint_32>(icc_bytes.size()));
            png_write_info(png, info);
            for (int y = 0; y < IH; ++y) png_write_row(png, red_rgb.data() + size_t(y) * IW * 3);
            png_write_end(png, nullptr);
            png_destroy_write_struct(&png, &info);
            fclose(fp);

            auto d = decode_image(icc_png);
            assert(d && d.width == IW && d.height == IH);
            const size_t mid = (16 * IW + 16) * 3;
            assert(d.rgb[mid + 2] > 180 && d.rgb[mid + 0] < 60);
        }

        // 2) TIFF with TIFFTAG_ICCPROFILE
        const std::string icc_tif = root + "/icc_swapped.tif";
        {
            TIFF* tif = TIFFOpen(icc_tif.c_str(), "w");
            assert(tif != nullptr);
            TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, IW);
            TIFFSetField(tif, TIFFTAG_IMAGELENGTH, IH);
            TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
            TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, IH);
            TIFFSetField(tif, TIFFTAG_ICCPROFILE, static_cast<uint32_t>(icc_bytes.size()), icc_bytes.data());
            for (int y = 0; y < IH; ++y) assert(TIFFWriteScanline(tif, red_rgb.data() + size_t(y) * IW * 3, y, 0) >= 0);
            TIFFClose(tif);

            auto d = decode_image(icc_tif);
            assert(d && d.width == IW && d.height == IH);
            const size_t mid = (16 * IW + 16) * 3;
            assert(d.rgb[mid + 2] > 180 && d.rgb[mid + 0] < 60);
        }

        // 3) JPEG with APP2 ICC_PROFILE marker
        const std::string icc_jpg = root + "/icc_swapped.jpg";
        {
            FILE* fp = fopen(icc_jpg.c_str(), "wb");
            assert(fp != nullptr);
            jpeg_compress_struct cinfo{};
            jpeg_error_mgr jerr{};
            cinfo.err = jpeg_std_error(&jerr);
            jpeg_create_compress(&cinfo);
            jpeg_stdio_dest(&cinfo, fp);
            cinfo.image_width = IW;
            cinfo.image_height = IH;
            cinfo.input_components = 3;
            cinfo.in_color_space = JCS_RGB;
            jpeg_set_defaults(&cinfo);
            jpeg_set_quality(&cinfo, 95, TRUE);
            jpeg_start_compress(&cinfo, TRUE);
            std::vector<uint8_t> marker(14 + icc_bytes.size());
            std::memcpy(marker.data(), "ICC_PROFILE\0", 12);
            marker[12] = 1; marker[13] = 1;
            std::memcpy(marker.data() + 14, icc_bytes.data(), icc_bytes.size());
            jpeg_write_marker(&cinfo, JPEG_APP0 + 2, marker.data(), static_cast<unsigned int>(marker.size()));
            for (int y = 0; y < IH; ++y) {
                JSAMPROW row = red_rgb.data() + size_t(y) * IW * 3;
                jpeg_write_scanlines(&cinfo, &row, 1);
            }
            jpeg_finish_compress(&cinfo);
            jpeg_destroy_compress(&cinfo);
            fclose(fp);

            auto d = decode_image(icc_jpg);
            assert(d && d.width == IW && d.height == IH);
            const size_t mid = (16 * IW + 16) * 3;
            assert(d.rgb[mid + 2] > 180 && d.rgb[mid + 0] < 60);
        }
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
    // Animated GIF multi-frame decode (2x2, 2 frames: red 150ms -> blue 250ms)
    {
        auto pack_gif_lzw_4px = [](uint8_t sym) -> std::vector<uint8_t> {
            // min_code_size=2 (clear=4, eoi=5, avail=6, codesize=3):
            // 4 (clear), sym (1px), sym (2px, defines 6=sym+sym), 6 (2px, defines 7 -> codesize=4), 5 (eoi, 4 bits)
            uint32_t bits = 0;
            int nbits = 0;
            auto push = [&](uint32_t code, int width) {
                bits |= (code << nbits);
                nbits += width;
            };
            push(4, 3);
            push(sym, 3);
            push(sym, 3);
            push(6, 3);
            push(5, 4);
            std::vector<uint8_t> out;
            while (nbits > 0) {
                out.push_back(static_cast<uint8_t>(bits & 0xFF));
                bits >>= 8;
                nbits -= 8;
            }
            return out;
        };
        std::vector<uint8_t> gif = {
            'G','I','F','8','9','a',
            2,0, 2,0,
            0x80, 0, 0,
            240,10,10, 10,10,240
        };
        auto append_frame = [&](uint8_t sym, uint16_t delay_cs) {
            gif.insert(gif.end(), {0x21, 0xF9, 0x04, 0x00,
                                   static_cast<uint8_t>(delay_cs & 0xFF),
                                   static_cast<uint8_t>(delay_cs >> 8), 0x00, 0x00});
            gif.insert(gif.end(), {0x2C, 0,0, 0,0, 2,0, 2,0, 0x00, 2});
            auto blk = pack_gif_lzw_4px(sym);
            gif.push_back(static_cast<uint8_t>(blk.size()));
            gif.insert(gif.end(), blk.begin(), blk.end());
            gif.push_back(0x00);
        };
        append_frame(0, 15);
        append_frame(1, 25);
        gif.push_back(0x3B);

        const std::string gif_path = root + "/anim.gif";
        {
            std::ofstream gf(gif_path, std::ios::binary | std::ios::trunc);
            gf.write(reinterpret_cast<const char*>(gif.data()), static_cast<std::streamsize>(gif.size()));
        }
        AnimatedImageData anim;
        assert(decode_animation_frames(gif_path, anim) && anim);
        assert(anim.width == 2 && anim.height == 2);
        assert(anim.frames_rgb.size() == 2 && anim.delays_ms.size() == 2);
        assert(anim.delays_ms[0] == 150 && anim.delays_ms[1] == 250);
        assert(anim.frames_rgb[0][0] == 240 && anim.frames_rgb[0][2] == 10); // Frame 0 red
        assert(anim.frames_rgb[1][0] == 10 && anim.frames_rgb[1][2] == 240); // Frame 1 blue

        // Static JPEG must return false quickly
        AnimatedImageData not_anim;
        assert(!decode_animation_frames(root + "/pixels.jpg", not_anim));
    }

    fs::remove_all(root);
}
