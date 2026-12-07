#include "pdf_image_provider.h"
#include "database.h"
#include "utils.h"
#include "gui/scan_coordinator.h"
#include "gui/thumbnail_pipeline.h"
#include "gui/full_res_loader.h"
#include "pdfimg.hpp"

#include <array>
#include <cassert>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>
#include <zlib.h>
#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif
#include <tiffio.h>

#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif

namespace fs = std::filesystem;

namespace {

std::vector<uint8_t> zlib_compress(const uint8_t* data, size_t size) {
    uLongf dest_len = compressBound(static_cast<uLong>(size));
    std::vector<uint8_t> out(dest_len);
    int rc = compress2(out.data(), &dest_len, data, static_cast<uLong>(size), Z_DEFAULT_COMPRESSION);
    assert(rc == Z_OK);
    out.resize(dest_len);
    return out;
}

// Helper to assemble a classic-xref PDF from numbered object bodies.
struct SimplePdfBuilder {
    std::vector<std::pair<int, std::string>> objects;

    void add_obj(int num, std::string body) {
        objects.emplace_back(num, std::move(body));
    }

    void add_stream_obj(int num, const std::string& dict_entries, const std::vector<uint8_t>& stream) {
        std::string body = "<< " + dict_entries + " /Length " + std::to_string(stream.size()) + " >>\nstream\n";
        body.append(reinterpret_cast<const char*>(stream.data()), stream.size());
        body += "\nendstream";
        objects.emplace_back(num, std::move(body));
    }

    std::string build(int root_obj_num, const std::string& extra_trailer = "") const {
        int max_obj = 0;
        for (const auto& [num, _] : objects) max_obj = std::max(max_obj, num);
        std::vector<size_t> offsets(static_cast<size_t>(max_obj) + 1, 0);

        std::string pdf = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
        for (const auto& [num, body] : objects) {
            offsets[num] = pdf.size();
            pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
        }
        const size_t xref_off = pdf.size();
        pdf += "xref\n0 " + std::to_string(max_obj + 1) + "\n";
        pdf += "0000000000 65535 f \n";
        for (int i = 1; i <= max_obj; ++i) {
            char line[32];
            if (offsets[i] > 0) {
                snprintf(line, sizeof(line), "%010zu 00000 n \n", offsets[i]);
            } else {
                snprintf(line, sizeof(line), "0000000000 65535 f \n");
            }
            pdf += line;
        }
        pdf += "trailer\n<< /Size " + std::to_string(max_obj + 1) +
               " /Root " + std::to_string(root_obj_num) + " 0 R " + extra_trailer + " >>\n";
        pdf += "startxref\n" + std::to_string(xref_off) + "\n%%EOF\n";
        return pdf;
    }
};

void write_bytes(const std::string& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    assert(out.is_open());
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    assert(out.good());
}

void write_bytes(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    assert(out.is_open());
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    assert(out.good());
}

// Generate raw CCITT Group 4 compressed strip data via libtiff in memory.
std::vector<uint8_t> make_ccitt_g4_strip(int w, int h, const std::vector<uint8_t>& packed_rows) {
    struct MemBuf {
        std::vector<uint8_t> data;
        toff_t pos = 0;
    } buf;

    auto read_proc = [](thandle_t h, void* ptr, tmsize_t sz) -> tmsize_t {
        auto* b = static_cast<MemBuf*>(h);
        if (b->pos >= b->data.size()) return 0;
        tmsize_t avail = static_cast<tmsize_t>(b->data.size() - b->pos);
        tmsize_t n = std::min(sz, avail);
        std::memcpy(ptr, b->data.data() + b->pos, static_cast<size_t>(n));
        b->pos += static_cast<toff_t>(n);
        return n;
    };
    auto write_proc = [](thandle_t h, void* ptr, tmsize_t sz) -> tmsize_t {
        auto* b = static_cast<MemBuf*>(h);
        if (b->pos + static_cast<toff_t>(sz) > b->data.size()) {
            b->data.resize(static_cast<size_t>(b->pos) + static_cast<size_t>(sz), 0);
        }
        std::memcpy(b->data.data() + b->pos, ptr, static_cast<size_t>(sz));
        b->pos += static_cast<toff_t>(sz);
        return sz;
    };
    auto seek_proc = [](thandle_t h, toff_t off, int whence) -> toff_t {
        auto* b = static_cast<MemBuf*>(h);
        if (whence == SEEK_SET) b->pos = off;
        else if (whence == SEEK_CUR) b->pos += off;
        else if (whence == SEEK_END) b->pos = b->data.size() + off;
        return b->pos;
    };
    auto close_proc = [](thandle_t) -> int { return 0; };
    auto size_proc = [](thandle_t h) -> toff_t { return static_cast<MemBuf*>(h)->data.size(); };

    TIFF* tif = TIFFClientOpen("mem_g4", "w", &buf, read_proc, write_proc, seek_proc, close_proc, size_proc, nullptr, nullptr);
    assert(tif);
    TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, static_cast<uint32_t>(w));
    TIFFSetField(tif, TIFFTAG_IMAGELENGTH, static_cast<uint32_t>(h));
    TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 1);
    TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 1);
    TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_CCITTFAX4);
    TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISWHITE);
    TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, static_cast<uint32_t>(h));
    const size_t row_bytes = static_cast<size_t>((w + 7) / 8);
    for (int y = 0; y < h; ++y) {
        assert(TIFFWriteScanline(tif, const_cast<uint8_t*>(packed_rows.data() + y * row_bytes), y, 0) == 1);
    }
    TIFFClose(tif);

    // Re-open in read mode to pull out the single raw G4 strip!
    buf.pos = 0;
    TIFF* rtif = TIFFClientOpen("mem_g4_r", "r", &buf, read_proc, write_proc, seek_proc, close_proc, size_proc, nullptr, nullptr);
    assert(rtif);
    uint64_t* bytecounts = nullptr;
    assert(TIFFGetField(rtif, TIFFTAG_STRIPBYTECOUNTS, &bytecounts) == 1 && bytecounts && bytecounts[0] > 0);
    std::vector<uint8_t> strip(static_cast<size_t>(bytecounts[0]));
    tmsize_t got = TIFFReadRawStrip(rtif, 0, strip.data(), static_cast<tmsize_t>(strip.size()));
    assert(got == static_cast<tmsize_t>(strip.size()));
    TIFFClose(rtif);
    return strip;
}

#ifdef PICEXPLORE_HAVE_OPENJPEG
std::vector<uint8_t> make_jp2_rgb(int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    opj_cparameters_t params;
    opj_set_default_encoder_parameters(&params);
    params.tcp_numlayers = 1;
    params.tcp_rates[0] = 0; // lossless
    params.cp_disto_alloc = 1;

    opj_image_cmptparm_t cmpt[3]{};
    for (int c = 0; c < 3; ++c) {
        cmpt[c].dx = 1; cmpt[c].dy = 1;
        cmpt[c].w = static_cast<OPJ_UINT32>(w);
        cmpt[c].h = static_cast<OPJ_UINT32>(h);
        cmpt[c].prec = 8; cmpt[c].sgnd = 0;
    }
    opj_image_t* img = opj_image_create(3, cmpt, OPJ_CLRSPC_SRGB);
    assert(img);
    img->x0 = 0; img->y0 = 0;
    img->x1 = static_cast<OPJ_UINT32>(w);
    img->y1 = static_cast<OPJ_UINT32>(h);
    const size_t n = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < n; ++i) {
        img->comps[0].data[i] = r;
        img->comps[1].data[i] = g;
        img->comps[2].data[i] = b;
    }

    struct OutMem {
        std::vector<uint8_t> bytes;
        size_t pos = 0;
    } out;

    opj_stream_t* stream = opj_stream_default_create(OPJ_FALSE);
    opj_stream_set_user_data(stream, &out, nullptr);
    opj_stream_set_write_function(stream, [](void* p_buf, OPJ_SIZE_T nb, void* ud) -> OPJ_SIZE_T {
        auto* m = static_cast<OutMem*>(ud);
        if (m->pos + nb > m->bytes.size()) m->bytes.resize(m->pos + nb, 0);
        std::memcpy(m->bytes.data() + m->pos, p_buf, nb);
        m->pos += nb;
        return nb;
    });
    opj_stream_set_skip_function(stream, [](OPJ_OFF_T nb, void* ud) -> OPJ_OFF_T {
        auto* m = static_cast<OutMem*>(ud);
        m->pos = static_cast<size_t>(static_cast<OPJ_OFF_T>(m->pos) + nb);
        return nb;
    });
    opj_stream_set_seek_function(stream, [](OPJ_OFF_T nb, void* ud) -> OPJ_BOOL {
        auto* m = static_cast<OutMem*>(ud);
        m->pos = static_cast<size_t>(nb);
        return OPJ_TRUE;
    });

    opj_codec_t* codec = opj_create_compress(OPJ_CODEC_JP2);
    assert(opj_setup_encoder(codec, &params, img));
    assert(opj_start_compress(codec, img, stream));
    assert(opj_encode(codec, stream));
    assert(opj_end_compress(codec, stream));
    opj_stream_destroy(stream);
    opj_destroy_codec(codec);
    opj_image_destroy(img);
    assert(!out.bytes.empty());
    return out.bytes;
}
#endif

void test_virtual_path_roundtrip() {
    assert(is_pdf_file("/home/user/NASA/report.pdf"));
    assert(is_pdf_file("/home/user/NASA/REPORT.PDF"));
    assert(!is_pdf_file("/home/user/NASA/report.pdf.bak"));
    assert(!is_pdf_file("/home/user/NASA/photo.jpg"));

    const std::string vp_str = make_virtual_pdf_path("/home/user/NASA/report.pdf", 12, 42, "JPG");
    assert(vp_str == "/home/user/NASA/report.pdf/p0012_obj0042.jpg");
    assert(is_image_file(vp_str));
    assert(is_image_file("/home/user/NASA/report.pdf/p0001_obj0005.jp2"));

    const auto parsed = parse_virtual_image_path(vp_str);
    assert(parsed.is_virtual);
    assert(parsed.container_path == "/home/user/NASA/report.pdf");
    assert(parsed.page == 12);
    assert(parsed.obj_num == 42);
    assert(parsed.ext == "jpg");

    assert(!parse_virtual_image_path("/home/user/NASA/photo.jpg").is_virtual);
    assert(!parse_virtual_image_path("/home/user/NASA/report.pdf/readme.txt").is_virtual);
    assert(!parse_virtual_image_path("/home/user/NASA/not_a_pdf/p0001_obj0001.jpg").is_virtual);
    std::cout << "[PASS] virtual path parsing & roundtrip\n";
}

void test_pdfimg_roundtrip(const std::string& base) {
    const std::string pdf_path = base + "/pdfimg_roundtrip.pdf";

    std::vector<uint8_t> img1(160 * 120 * 3);
    for (size_t i = 0; i < 160 * 120; ++i) {
        img1[i * 3 + 0] = 220;
        img1[i * 3 + 1] = 40;
        img1[i * 3 + 2] = 60;
    }
    std::vector<uint8_t> img2(128 * 96 * 3);
    for (size_t i = 0; i < 128 * 96; ++i) {
        img2[i * 3 + 0] = 30;
        img2[i * 3 + 1] = 180;
        img2[i * 3 + 2] = 90;
    }

    pdfimg::PDFDocument doc;
    assert(doc.open_stream(pdf_path));
    doc.add_image_page(img1.data(), 160, 120, 160 * 3, true, pdfimg::CompressionType::JPEG, 150.0, 92);
    doc.add_image_page(img2.data(), 128, 96, 128 * 3, true, pdfimg::CompressionType::Flate, 150.0);
    assert(doc.save(pdf_path));

    const auto& provider = default_pdf_image_provider();
    std::vector<PdfImageDescriptor> list;
    std::string err;
    assert(provider.list_images(pdf_path, list, 64, &err));
    assert(list.size() == 2);

    assert(list[0].page == 1 && list[0].width == 160 && list[0].height == 120 && list[0].ext == "jpg");
    assert(list[1].page == 2 && list[1].width == 128 && list[1].height == 96 && list[1].ext == "png");

    // Full-res & downscaled decode
    auto dec1 = provider.decode_image(pdf_path, list[0].obj_num, 0, 0);
    assert(dec1 && dec1.width == 160 && dec1.height == 120);
    assert(dec1.rgb[0] > 200 && dec1.rgb[1] < 65 && dec1.rgb[2] < 85);

    auto dec1_small = provider.decode_image(pdf_path, list[0].obj_num, 80, 80);
    assert(dec1_small && dec1_small.width <= 80 && dec1_small.height <= 80);

    auto dec2 = provider.decode_image(pdf_path, list[1].obj_num, 0, 0);
    assert(dec2 && dec2.width == 128 && dec2.height == 96);
    assert(dec2.rgb[0] == 30 && dec2.rgb[1] == 180 && dec2.rgb[2] == 90);

    // Native JPEG extraction and PNG extraction
    auto ext1 = provider.extract_image(pdf_path, list[0].obj_num);
    assert(ext1 && ext1.ext == "jpg" && ext1.bytes.size() > 100);
    assert(ext1.bytes[0] == 0xFF && ext1.bytes[1] == 0xD8);

    auto ext2 = provider.extract_image(pdf_path, list[1].obj_num);
    assert(ext2 && ext2.ext == "png" && ext2.bytes.size() > 64);
    assert(ext2.bytes[0] == 0x89 && ext2.bytes[1] == 'P' && ext2.bytes[2] == 'N' && ext2.bytes[3] == 'G');

    std::cout << "[PASS] pdfimg DCTDecode + FlateDecode roundtrip\n";
}

void test_synthetic_pdf_features(const std::string& base) {
    const auto& provider = default_pdf_image_provider();

    // 1. Classic PDF with inherited Resources, nested Form XObject, SMask compositing,
    //    PNG Predictor 12, ImageMask skip, <64px noise skip, Indexed palette, CMYK,
    //    CCITT G4, optional JPXDecode, and repeated XObject deduplication.
    {
        const std::string pdf_path = base + "/synthetic_features.pdf";
        SimplePdfBuilder b;

        // Obj 1: Catalog
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        // Obj 2: Pages (with INHERITED /Resources!)
        b.add_obj(2,
            "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 "
            "/Resources << /XObject << "
            "/ImSmask 10 0 R /ImMask 12 0 R /ImTiny 13 0 R /ImIdx 14 0 R /ImCmyk 15 0 R /ImG4 16 0 R "
#ifdef PICEXPLORE_HAVE_OPENJPEG
            "/ImJp2 17 0 R "
#endif
            "/Fm1 20 0 R >> >> >>");
        // Obj 3: Page 1 (inherits Resources from Obj 2!)
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] >>");
        // Obj 4: Page 2 (references /ImSmask again to test per-PDF obj_num deduplication!)
        b.add_obj(4, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << /ImDup 10 0 R >> >> >>");

        // Obj 10: 64x64 RGB FlateDecode with PNG Predictor 12 (Up filter) + /SMask 11 0 R
        // Solid red (240, 20, 10) in RGB; with Up predictor, row 0 = [2, raw], rows 1..63 = [2, 0,0,...]
        std::vector<uint8_t> pred_raw;
        pred_raw.reserve(64 * (1 + 64 * 3));
        for (int y = 0; y < 64; ++y) {
            pred_raw.push_back(2); // PNG Up filter
            for (int x = 0; x < 64; ++x) {
                if (y == 0) {
                    pred_raw.push_back(240);
                    pred_raw.push_back(20);
                    pred_raw.push_back(10);
                } else {
                    pred_raw.push_back(0);
                    pred_raw.push_back(0);
                    pred_raw.push_back(0);
                }
            }
        }
        auto pred_z = zlib_compress(pred_raw.data(), pred_raw.size());
        b.add_stream_obj(10,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8 "
            "/Filter /FlateDecode /DecodeParms << /Predictor 12 /Colors 3 /BitsPerComponent 8 /Columns 64 >> "
            "/SMask 11 0 R",
            pred_z);

        // Obj 11: SMask (left half alpha=255 opaque, right half alpha=0 transparent)
        std::vector<uint8_t> alpha_raw(64 * 64, 0);
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 32; ++x) alpha_raw[y * 64 + x] = 255;
        }
        auto alpha_z = zlib_compress(alpha_raw.data(), alpha_raw.size());
        b.add_stream_obj(11,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceGray /BitsPerComponent 8 "
            "/Filter /FlateDecode",
            alpha_z);

        // Obj 12: ImageMask true (MUST BE SKIPPED!)
        std::vector<uint8_t> mask_raw(64 * 8, 0xFF);
        b.add_stream_obj(12,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ImageMask true /BitsPerComponent 1",
            mask_raw);

        // Obj 13: Tiny 32x32 noise artifact (filtered at min_dim=64, visible at min_dim=16)
        std::vector<uint8_t> tiny_raw(32 * 32 * 3, 128);
        b.add_stream_obj(13,
            "/Type /XObject /Subtype /Image /Width 32 /Height 32 /ColorSpace /DeviceRGB /BitsPerComponent 8",
            tiny_raw);

        // Obj 14: Indexed 4-bit palette 64x64 (index 0 = blue (10,20,250), index 1 = green (20,230,30))
        std::vector<uint8_t> idx_raw(64 * 32, 0x01); // alternating pixel 0 (idx 0) and pixel 1 (idx 1)
        b.add_stream_obj(14,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /BitsPerComponent 4 "
            "/ColorSpace [/Indexed /DeviceRGB 1 <0A14FA14E61E>]",
            idx_raw);

        // Obj 15: DeviceCMYK 64x64 (C=0, M=255, Y=255, K=0 => Red (255, 0, 0))
        std::vector<uint8_t> cmyk_raw(64 * 64 * 4);
        for (size_t i = 0; i < 64 * 64; ++i) {
            cmyk_raw[i * 4 + 0] = 0;
            cmyk_raw[i * 4 + 1] = 255;
            cmyk_raw[i * 4 + 2] = 255;
            cmyk_raw[i * 4 + 3] = 0;
        }
        b.add_stream_obj(15,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceCMYK /BitsPerComponent 8",
            cmyk_raw);

        // Obj 16: CCITTFaxDecode Group 4 (K=-1), 64x64, top half black, bottom half white
        // Using PDF convention: /BlackIs1 true paired with /Decode [1 0] (black=1 -> 0, white=0 -> 255)
        std::vector<uint8_t> g4_bits(64 * 8, 0x00);
        for (int y = 0; y < 32; ++y) {
            std::memset(g4_bits.data() + y * 8, 0xFF, 8);
        }
        auto g4_strip = make_ccitt_g4_strip(64, 64, g4_bits);
        b.add_stream_obj(16,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceGray /BitsPerComponent 1 "
            "/Decode [1 0] /Filter /CCITTFaxDecode /DecodeParms << /K -1 /Columns 64 /Rows 64 /BlackIs1 true >>",
            g4_strip);

#ifdef PICEXPLORE_HAVE_OPENJPEG
        // Obj 17: JPXDecode 64x64 RGB (100, 150, 200)
        auto jp2_bytes = make_jp2_rgb(64, 64, 100, 150, 200);
        b.add_stream_obj(17,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8 "
            "/Filter /JPXDecode",
            jp2_bytes);
#endif

        // Obj 20: Nested Form XObject containing Obj 21 (64x64 Gray image)
        b.add_stream_obj(20,
            "/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /ImNested 21 0 R >> >>",
            {'q', ' ', 'Q'});
        std::vector<uint8_t> gray_raw(64 * 64, 77);
        b.add_stream_obj(21,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceGray /BitsPerComponent 8",
            gray_raw);

        write_bytes(pdf_path, b.build(1));

        std::vector<PdfImageDescriptor> list;
        assert(provider.list_images(pdf_path, list, 64));
        // Expected objects: 10 (SMask image), 14 (Indexed), 15 (CMYK), 16 (G4), [17 (JP2)], 21 (nested Form).
        // Excluded: 11 (SMask), 12 (ImageMask), 13 (32x32 tiny), duplicate 10 on page 2!
#ifdef PICEXPLORE_HAVE_OPENJPEG
        assert(list.size() == 6);
#else
        assert(list.size() == 5);
#endif
        for (const auto& d : list) {
            assert(d.obj_num != 11 && d.obj_num != 12 && d.obj_num != 13);
        }

        // With min_dim=16, Obj 13 (32x32) should now appear too.
        std::vector<PdfImageDescriptor> list_small;
        assert(provider.list_images(pdf_path, list_small, 16));
        assert(list_small.size() == list.size() + 1);

        // Verify Obj 10: PNG Predictor 12 + SMask composited onto white
        auto d10 = provider.decode_image(pdf_path, 10, 0, 0);
        assert(d10 && d10.width == 64 && d10.height == 64);
        // Left side (x=10, y=32): opaque red (240, 20, 10)
        const size_t left_px = (32 * 64 + 10) * 3;
        assert(d10.rgb[left_px + 0] == 240 && d10.rgb[left_px + 1] == 20 && d10.rgb[left_px + 2] == 10);
        // Right side (x=50, y=32): alpha=0 composited onto white (255, 255, 255)
        const size_t right_px = (32 * 64 + 50) * 3;
        assert(d10.rgb[right_px + 0] == 255 && d10.rgb[right_px + 1] == 255 && d10.rgb[right_px + 2] == 255);

        // Verify Obj 14: Indexed 4-bit palette
        auto d14 = provider.decode_image(pdf_path, 14, 0, 0);
        assert(d14 && d14.width == 64 && d14.height == 64);
        assert(d14.rgb[0] == 10 && d14.rgb[1] == 20 && d14.rgb[2] == 250);
        assert(d14.rgb[3] == 20 && d14.rgb[4] == 230 && d14.rgb[5] == 30);

        // Verify Obj 15: DeviceCMYK -> RGB
        auto d15 = provider.decode_image(pdf_path, 15, 0, 0);
        assert(d15 && d15.width == 64 && d15.height == 64);
        assert(d15.rgb[0] == 255 && d15.rgb[1] == 0 && d15.rgb[2] == 0);

        // Verify Obj 16: CCITT Group 4 (top half black, bottom half white)
        auto d16 = provider.decode_image(pdf_path, 16, 0, 0);
        assert(d16 && d16.width == 64 && d16.height == 64);
        assert(d16.rgb[(10 * 64 + 10) * 3] == 0);
        assert(d16.rgb[(50 * 64 + 10) * 3] == 255);

#ifdef PICEXPLORE_HAVE_OPENJPEG
        // Verify Obj 17: JPXDecode
        auto d17 = provider.decode_image(pdf_path, 17, 0, 0);
        assert(d17 && d17.width == 64 && d17.height == 64);
        assert(d17.rgb[0] == 100 && d17.rgb[1] == 150 && d17.rgb[2] == 200);
        auto e17 = provider.extract_image(pdf_path, 17);
        assert(e17 && e17.ext == "jp2" && !e17.bytes.empty());
#endif

        // Verify Obj 21: Nested Form XObject Gray
        auto d21 = provider.decode_image(pdf_path, 21, 0, 0);
        assert(d21 && d21.width == 64 && d21.height == 64);
        assert(d21.rgb[0] == 77 && d21.rgb[1] == 77 && d21.rgb[2] == 77);
    }

    // 2. PDF 1.5+ /Type /XRef stream + /Type /ObjStm compressed object stream
    {
        const std::string pdf_path = base + "/pdf15_objstm.pdf";
        // Put Obj 1 (Catalog), Obj 2 (Pages), Obj 3 (Page) inside ObjStm 4!
        const std::string s1 = "<< /Type /Catalog /Pages 2 0 R >>";
        const std::string s2 = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
        const std::string s3 = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << /XObject << /Im1 5 0 R >> >> >>";
        const std::string header = "1 0 2 " + std::to_string(s1.size() + 1) +
                                   " 3 " + std::to_string(s1.size() + 1 + s2.size() + 1) + " ";
        const std::string objstm_plain = header + s1 + "\n" + s2 + "\n" + s3;
        auto objstm_z = zlib_compress(reinterpret_cast<const uint8_t*>(objstm_plain.data()), objstm_plain.size());

        std::vector<uint8_t> img_raw(64 * 64 * 3);
        for (size_t i = 0; i < 64 * 64; ++i) {
            img_raw[i * 3 + 0] = 12;
            img_raw[i * 3 + 1] = 34;
            img_raw[i * 3 + 2] = 56;
        }
        auto img_z = zlib_compress(img_raw.data(), img_raw.size());

        std::string pdf = "%PDF-1.5\n%\xE2\xE3\xCF\xD3\n";
        const size_t off4 = pdf.size();
        pdf += "4 0 obj\n<< /Type /ObjStm /N 3 /First " + std::to_string(header.size()) +
               " /Filter /FlateDecode /Length " + std::to_string(objstm_z.size()) + " >>\nstream\n";
        pdf.append(reinterpret_cast<const char*>(objstm_z.data()), objstm_z.size());
        pdf += "\nendstream\nendobj\n";

        const size_t off5 = pdf.size();
        pdf += "5 0 obj\n<< /Type /XObject /Subtype /Image /Width 64 /Height 64 "
               "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode /Length " +
               std::to_string(img_z.size()) + " >>\nstream\n";
        pdf.append(reinterpret_cast<const char*>(img_z.data()), img_z.size());
        pdf += "\nendstream\nendobj\n";

        // Obj 6: /Type /XRef stream with /W [1 4 1] for objects 0..6
        const size_t off6 = pdf.size();
        std::vector<uint8_t> xref_entries;
        auto push_entry = [&](uint8_t type, uint32_t f2, uint8_t f3) {
            xref_entries.push_back(type);
            xref_entries.push_back(static_cast<uint8_t>((f2 >> 24) & 0xFF));
            xref_entries.push_back(static_cast<uint8_t>((f2 >> 16) & 0xFF));
            xref_entries.push_back(static_cast<uint8_t>((f2 >> 8) & 0xFF));
            xref_entries.push_back(static_cast<uint8_t>(f2 & 0xFF));
            xref_entries.push_back(f3);
        };
        push_entry(0, 0, 255);                         // 0: free
        push_entry(2, 4, 0);                           // 1: compressed in ObjStm 4 idx 0
        push_entry(2, 4, 1);                           // 2: compressed in ObjStm 4 idx 1
        push_entry(2, 4, 2);                           // 3: compressed in ObjStm 4 idx 2
        push_entry(1, static_cast<uint32_t>(off4), 0); // 4: ObjStm
        push_entry(1, static_cast<uint32_t>(off5), 0); // 5: Image
        push_entry(1, static_cast<uint32_t>(off6), 0); // 6: XRef itself

        auto xref_z = zlib_compress(xref_entries.data(), xref_entries.size());
        pdf += "6 0 obj\n<< /Type /XRef /Size 7 /W [1 4 1] /Root 1 0 R /Filter /FlateDecode /Length " +
               std::to_string(xref_z.size()) + " >>\nstream\n";
        pdf.append(reinterpret_cast<const char*>(xref_z.data()), xref_z.size());
        pdf += "\nendstream\nendobj\n";
        pdf += "startxref\n" + std::to_string(off6) + "\n%%EOF\n";

        write_bytes(pdf_path, pdf);

        std::vector<PdfImageDescriptor> list;
        assert(provider.list_images(pdf_path, list, 64));
        assert(list.size() == 1 && list[0].obj_num == 5 && list[0].page == 1);
        auto dec = provider.decode_image(pdf_path, 5, 0, 0);
        assert(dec && dec.width == 64 && dec.height == 64);
        assert(dec.rgb[0] == 12 && dec.rgb[1] == 34 && dec.rgb[2] == 56);
    }

    // 3. Corrupt / encrypted PDF rejection
    {
        const std::string corrupt_path = base + "/corrupt.pdf";
        write_bytes(corrupt_path, "%PDF-1.7\nnot a real pdf at all\n");
        std::vector<PdfImageDescriptor> list;
        assert(!provider.list_images(corrupt_path, list, 64));

        const std::string enc_path = base + "/encrypted.pdf";
        SimplePdfBuilder eb;
        eb.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        eb.add_obj(2, "<< /Type /Pages /Kids [] /Count 0 >>");
        eb.add_obj(3, "<< /Filter /Standard /V 2 /R 3 >>");
        write_bytes(enc_path, eb.build(1, "/Encrypt 3 0 R"));
        assert(!provider.list_images(enc_path, list, 64));
    }

    std::cout << "[PASS] synthetic PDF features (ObjStm, XRef stream, SMask, Predictor, Indexed, CMYK, G4, JP2, error handling)\n";
}

void test_end_to_end_scanner_db_dedup_gc(const std::string& base) {
    const std::string dir = base + "/e2e";
    const std::string db_path = base + "/e2e.db";
    const std::string cache_dir = base + "/cache";
    fs::create_directories(dir);
    fs::create_directories(cache_dir);

    // Create a standalone JPEG image and embed the EXACT same JPEG bytes into report.pdf!
    std::vector<uint8_t> shared_rgb(128 * 96 * 3);
    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 128; ++x) {
            shared_rgb[(y * 128 + x) * 3 + 0] = static_cast<uint8_t>(x * 2);
            shared_rgb[(y * 128 + x) * 3 + 1] = static_cast<uint8_t>(y * 2);
            shared_rgb[(y * 128 + x) * 3 + 2] = 150;
        }
    }
    const auto shared_jpeg = encode_jpeg(shared_rgb.data(), 128, 96, 90);
    const std::string standalone_path = normalize_path(dir + "/standalone.jpg");
    write_bytes(standalone_path, shared_jpeg);

    // Build report.pdf containing shared_jpeg on page 1 and a distinct Flate RGB image on page 2.
    const std::string report_pdf = normalize_path(dir + "/report.pdf");
    {
        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << /Im0 5 0 R >> >> >>");
        b.add_obj(4, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << /Im1 6 0 R >> >> >>");
        b.add_stream_obj(5,
            "/Type /XObject /Subtype /Image /Width 128 /Height 96 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode",
            shared_jpeg);
        std::vector<uint8_t> unique_rgb(96 * 96 * 3, 200);
        auto unique_z = zlib_compress(unique_rgb.data(), unique_rgb.size());
        b.add_stream_obj(6,
            "/Type /XObject /Subtype /Image /Width 96 /Height 96 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode",
            unique_z);
        write_bytes(report_pdf, b.build(1));
    }

    const std::string vpath_p1 = make_virtual_pdf_path(report_pdf, 1, 5, "jpg");
    const std::string vpath_p2 = make_virtual_pdf_path(report_pdf, 2, 6, "png");

    // 1. Verify byte-for-byte hash equality between standalone JPEG and PDF-embedded JPEG!
    std::string h_standalone, h_embedded_jpg, h_embedded_png;
    assert(compute_file_hash(standalone_path, h_standalone));
    assert(compute_file_hash(vpath_p1, h_embedded_jpg));
    assert(compute_file_hash(vpath_p2, h_embedded_png));
    assert(h_standalone == h_embedded_jpg);
    assert(h_standalone != h_embedded_png);

    // 2. Verify ScanCoordinator discovers standalone.jpg + both PDF virtual images
    {
        moodycamel::ConcurrentQueue<UpdateEvent> queue;
        ScanCoordinator scanner(dir, queue, db_path, 1);
        scanner.start();
        std::vector<std::string> discovered;
        bool done = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            UpdateEvent ev;
            while (queue.try_dequeue(ev)) {
                if (ev.type == UpdateEvent::Type::IMAGE_DISCOVERED) {
                    discovered.push_back(ev.image.filepath);
                } else if (ev.type == UpdateEvent::Type::SCAN_COMPLETE) {
                    done = true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        scanner.stop();
        assert(done);
        assert(discovered.size() == 3);
    }

    // 3. Verify LMDB container cache persisted, parallel scan populates thumbnails & shared hash, and GC works!
    {
        DatabaseManager db;
        assert(db.open(db_path));

        CachedPdfContainer cached;
        assert(db.get_pdf_container(report_pdf, cached));
        assert(cached.images.size() == 2);

        Timer timer;
        StatusReporter reporter(60);
        int processed = db.scan_directory_parallel(dir, timer, reporter, 2, true, true);
        assert(processed == 3);

        auto shared_paths = db.get_paths_for_hash(h_standalone);
        assert(shared_paths.size() == 2);

        // FullResLoader works on virtual PDF path
        moodycamel::ConcurrentQueue<UpdateEvent> fq;
        FullResLoader loader(fq, 1);
        loader.request(0, vpath_p2, 1, 1);
        bool full_ready = false;
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!full_ready && std::chrono::steady_clock::now() < dl) {
            UpdateEvent ev;
            while (fq.try_dequeue(ev)) {
                if (ev.type == UpdateEvent::Type::FULL_RES_READY) {
                    assert(ev.full_res.width == 96 && ev.full_res.height == 96);
                    full_ready = true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(full_ready);

        // GC while report.pdf still exists must prune 0 entries!
        int pruned_alive = db.garbage_collect(cache_dir);
        assert(pruned_alive == 0);
        assert(db.get_paths_for_hash(h_standalone).size() == 2);
        assert(db.get_paths_for_hash(h_embedded_png).size() == 1);

        // Delete report.pdf -> GC must prune unique page-2 image, remove page-1 virtual path from shared hash,
        // keep standalone.jpg intact, and prune dbi_containers entry!
        fs::remove(report_pdf);
        int pruned_after_del = db.garbage_collect(cache_dir);
        assert(pruned_after_del == 1);
        auto remaining = db.get_paths_for_hash(h_standalone);
        assert(remaining.size() == 1 && remaining[0] == standalone_path);
        assert(db.get_paths_for_hash(h_embedded_png).empty());
        assert(!db.get_pdf_container(report_pdf, cached));
    }

    std::cout << "[PASS] end-to-end scanner, LMDB v4 container cache, cross-dedup, FullResLoader, and GC\n";
}

// Independent minimal encrypt helpers for testing Standard Security Handler R2/R3/R4/R5.
namespace enc_test {

std::array<uint8_t, 16> md5(const uint8_t* data, size_t len) {
    static constexpr uint32_t k[64] = {
        0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
        0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
        0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
        0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
        0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
        0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
        0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
        0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
    };
    static constexpr uint32_t s[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    uint32_t a0 = 0x67452301u, b0 = 0xefcdab89u, c0 = 0x98badcfeu, d0 = 0x10325476u;
    const size_t nlen = ((len + 8) / 64 + 1) * 64;
    std::vector<uint8_t> msg(nlen, 0);
    if (len > 0) std::memcpy(msg.data(), data, len);
    msg[len] = 0x80;
    uint64_t bl = uint64_t(len) * 8;
    for (int i = 0; i < 8; ++i) msg[nlen - 8 + i] = uint8_t((bl >> (i * 8)) & 0xFF);
    auto rotl = [](uint32_t x, uint32_t r) { return (x << r) | (x >> (32 - r)); };
    for (size_t off = 0; off < nlen; off += 64) {
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = msg.data() + off + i * 4;
            m[i] = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
        }
        uint32_t A = a0, B = b0, C = c0, D = d0;
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t F = (i < 16) ? ((B & C) | ((~B) & D)) : (i < 32) ? ((D & B) | ((~D) & C)) : (i < 48) ? (B ^ C ^ D) : (C ^ (B | (~D)));
            uint32_t g = (i < 16) ? i : (i < 32) ? ((5 * i + 1) & 15) : (i < 48) ? ((3 * i + 5) & 15) : ((7 * i) & 15);
            uint32_t t = D; D = C; C = B; B = B + rotl(A + F + k[i] + m[g], s[i]); A = t;
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }
    std::array<uint8_t, 16> out{};
    uint32_t st[4] = {a0, b0, c0, d0};
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) out[i * 4 + j] = uint8_t((st[i] >> (j * 8)) & 0xFF);
    return out;
}

std::array<uint8_t, 32> sha256(const uint8_t* data, size_t len) {
    static constexpr uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t h[8] = {0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u};
    const size_t nlen = ((len + 8) / 64 + 1) * 64;
    std::vector<uint8_t> msg(nlen, 0);
    if (len > 0) std::memcpy(msg.data(), data, len);
    msg[len] = 0x80;
    uint64_t bl = uint64_t(len) * 8;
    for (int i = 0; i < 8; ++i) msg[nlen - 1 - i] = uint8_t((bl >> (i * 8)) & 0xFF);
    auto rotr = [](uint32_t x, uint32_t r) { return (x >> r) | (x << (32 - r)); };
    for (size_t off = 0; off < nlen; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = msg.data() + off + i * 4;
            w[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ ((~e) & g)) + k[i] + w[i];
            uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    std::array<uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 4; ++j) out[i * 4 + j] = uint8_t((h[i] >> ((3 - j) * 8)) & 0xFF);
    return out;
}

void rc4(const uint8_t* key, size_t klen, uint8_t* data, size_t dlen) {
    uint8_t S[256];
    for (int i = 0; i < 256; ++i) S[i] = uint8_t(i);
    uint8_t j = 0;
    for (int i = 0; i < 256; ++i) { j = uint8_t(j + S[i] + key[i % klen]); std::swap(S[i], S[j]); }
    uint8_t i = 0; j = 0;
    for (size_t k = 0; k < dlen; ++k) {
        i = uint8_t(i + 1); j = uint8_t(j + S[i]); std::swap(S[i], S[j]);
        data[k] ^= S[uint8_t(S[i] + S[j])];
    }
}

std::vector<uint8_t> aes_cbc_encrypt(const uint8_t* key, size_t klen, const uint8_t iv[16],
                                     const std::vector<uint8_t>& plain, bool add_pkcs7) {
    static constexpr uint8_t sbox[256] = {
        0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
        0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
        0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
        0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
        0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
        0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
        0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
        0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
        0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
        0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
        0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
        0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
        0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
        0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
        0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
        0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
    };
    static constexpr uint8_t rcon[11] = {0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    const int nk = int(klen / 4), nr = nk + 6;
    uint8_t rk[240]{};
    std::memcpy(rk, key, klen);
    int gen = int(klen), ri = 1;
    while (gen < (nr + 1) * 16) {
        uint8_t tmp[4]; std::memcpy(tmp, rk + gen - 4, 4);
        if ((gen % int(klen)) == 0) {
            uint8_t t = tmp[0]; tmp[0] = sbox[tmp[1]] ^ rcon[ri++]; tmp[1] = sbox[tmp[2]]; tmp[2] = sbox[tmp[3]]; tmp[3] = sbox[t];
        } else if (nk == 8 && (gen % int(klen)) == 16) {
            for (int c = 0; c < 4; ++c) tmp[c] = sbox[tmp[c]];
        }
        for (int c = 0; c < 4; ++c) rk[gen + c] = rk[gen - int(klen) + c] ^ tmp[c];
        gen += 4;
    }
    auto xtime = [](uint8_t x) -> uint8_t { return uint8_t((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); };
    std::vector<uint8_t> in = plain;
    if (add_pkcs7) {
        uint8_t pad = uint8_t(16 - (in.size() % 16));
        in.insert(in.end(), pad, pad);
    }
    std::vector<uint8_t> out(in.size());
    uint8_t prev[16]; std::memcpy(prev, iv, 16);
    for (size_t off = 0; off < in.size(); off += 16) {
        uint8_t st[16];
        for (int i = 0; i < 16; ++i) st[i] = in[off + i] ^ prev[i] ^ rk[i];
        for (int r = 1; r <= nr; ++r) {
            for (int i = 0; i < 16; ++i) st[i] = sbox[st[i]];
            uint8_t t = st[1]; st[1] = st[5]; st[5] = st[9]; st[9] = st[13]; st[13] = t;
            std::swap(st[2], st[10]); std::swap(st[6], st[14]);
            t = st[15]; st[15] = st[11]; st[11] = st[7]; st[7] = st[3]; st[3] = t;
            if (r < nr) {
                for (int c = 0; c < 4; ++c) {
                    uint8_t a0 = st[c*4+0], a1 = st[c*4+1], a2 = st[c*4+2], a3 = st[c*4+3];
                    uint8_t xr = a0 ^ a1 ^ a2 ^ a3;
                    st[c*4+0] ^= xr ^ xtime(a0 ^ a1);
                    st[c*4+1] ^= xr ^ xtime(a1 ^ a2);
                    st[c*4+2] ^= xr ^ xtime(a2 ^ a3);
                    st[c*4+3] ^= xr ^ xtime(a3 ^ a0);
                }
            }
            for (int i = 0; i < 16; ++i) st[i] ^= rk[r * 16 + i];
        }
        std::memcpy(out.data() + off, st, 16);
        std::memcpy(prev, st, 16);
    }
    return out;
}

std::string to_hex(const uint8_t* p, size_t n) {
    static constexpr char h[] = "0123456789ABCDEF";
    std::string out; out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) { out.push_back(h[p[i] >> 4]); out.push_back(h[p[i] & 0xF]); }
    return out;
}

} // namespace enc_test

void test_encrypted_pdfs(const std::string& base) {
    static constexpr uint8_t kPad[32] = {
        0x28,0xBF,0x4E,0x5E,0x4E,0x75,0x8A,0x41,0x64,0x00,0x4E,0x56,0xFF,0xFA,0x01,0x08,
        0x2E,0x2E,0x00,0xB6,0xD0,0x68,0x3E,0x80,0x2F,0x0C,0xA9,0xFE,0x64,0x53,0x69,0x7A
    };
    const auto& provider = default_pdf_image_provider();
    const uint8_t file_id[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const std::string id_hex = enc_test::to_hex(file_id, 16);
    const uint8_t owner_o[32] = {
        0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00,
        0x10,0x20,0x30,0x40,0x50,0x60,0x70,0x80,0x90,0xA0,0xB0,0xC0,0xD0,0xE0,0xF0,0x01
    };
    const int32_t perm_p = -3904;

    auto derive_legacy_key = [&](const std::string& user_pw, int R, size_t key_len) {
        uint8_t padded[32];
        size_t n = std::min<size_t>(user_pw.size(), 32);
        std::memcpy(padded, user_pw.data(), n);
        if (n < 32) std::memcpy(padded + n, kPad, 32 - n);
        std::vector<uint8_t> buf(padded, padded + 32);
        buf.insert(buf.end(), owner_o, owner_o + 32);
        uint32_t p32 = uint32_t(perm_p);
        buf.push_back(uint8_t(p32 & 0xFF)); buf.push_back(uint8_t((p32 >> 8) & 0xFF));
        buf.push_back(uint8_t((p32 >> 16) & 0xFF)); buf.push_back(uint8_t((p32 >> 24) & 0xFF));
        buf.insert(buf.end(), file_id, file_id + 16);
        auto d = enc_test::md5(buf.data(), buf.size());
        if (R >= 3) for (int i = 0; i < 50; ++i) d = enc_test::md5(d.data(), key_len);
        return std::vector<uint8_t>(d.begin(), d.begin() + key_len);
    };

    auto make_u = [&](const std::vector<uint8_t>& fk, int R) {
        std::array<uint8_t, 32> u{};
        if (R == 2) {
            std::memcpy(u.data(), kPad, 32);
            enc_test::rc4(fk.data(), fk.size(), u.data(), 32);
        } else {
            std::vector<uint8_t> in(kPad, kPad + 32);
            in.insert(in.end(), file_id, file_id + 16);
            auto h = enc_test::md5(in.data(), in.size());
            std::vector<uint8_t> k(fk.size());
            for (int i = 0; i < 20; ++i) {
                for (size_t j = 0; j < fk.size(); ++j) k[j] = uint8_t(fk[j] ^ uint8_t(i));
                enc_test::rc4(k.data(), k.size(), h.data(), 16);
            }
            std::memcpy(u.data(), h.data(), 16);
        }
        return u;
    };

    auto obj_key = [&](const std::vector<uint8_t>& fk, int obj_num, bool aes) {
        std::vector<uint8_t> in = fk;
        in.push_back(uint8_t(obj_num & 0xFF)); in.push_back(uint8_t((obj_num >> 8) & 0xFF));
        in.push_back(uint8_t((obj_num >> 16) & 0xFF)); in.push_back(0); in.push_back(0);
        if (aes) in.insert(in.end(), {'s','A','l','T'});
        auto d = enc_test::md5(in.data(), in.size());
        size_t len = std::min<size_t>(fk.size() + 5, 16);
        return std::vector<uint8_t>(d.begin(), d.begin() + len);
    };

    // 1. V1/R2 RC4-40 empty-password PDF with encrypted Indexed palette string + encrypted stream
    {
        const std::string pdf_path = base + "/enc_r2_rc4_40.pdf";
        auto fk = derive_legacy_key("", 2, 5);
        auto u = make_u(fk, 2);
        auto ok5 = obj_key(fk, 5, false);

        std::vector<uint8_t> pal = {11, 222, 33}; // index 0 = (11, 222, 33)
        enc_test::rc4(ok5.data(), ok5.size(), pal.data(), pal.size());
        std::vector<uint8_t> raw(64 * 64, 0);
        auto z = zlib_compress(raw.data(), raw.size());
        enc_test::rc4(ok5.data(), ok5.size(), z.data(), z.size());

        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << /XObject << /Im1 5 0 R >> >> >>");
        b.add_obj(4, "<< /Filter /Standard /V 1 /R 2 /P " + std::to_string(perm_p) +
                     " /O <" + enc_test::to_hex(owner_o, 32) + "> /U <" + enc_test::to_hex(u.data(), 32) + "> >>");
        b.add_stream_obj(5,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /BitsPerComponent 8 "
            "/ColorSpace [/Indexed /DeviceRGB 0 <" + enc_test::to_hex(pal.data(), pal.size()) + ">] /Filter /FlateDecode", z);
        write_bytes(pdf_path, b.build(1, "/Encrypt 4 0 R /ID [<" + id_hex + "> <" + id_hex + ">]"));

        std::vector<PdfImageDescriptor> list;
        assert(provider.list_images(pdf_path, list, 64));
        assert(list.size() == 1);
        auto dec = provider.decode_image(pdf_path, 5, 0, 0);
        assert(dec && dec.width == 64 && dec.height == 64);
        assert(dec.rgb[0] == 11 && dec.rgb[1] == 222 && dec.rgb[2] == 33);
    }

    // 2. V2/R3 RC4-128 empty-password PDF + non-empty password rejection test
    {
        auto fk_empty = derive_legacy_key("", 3, 16);
        auto u_empty = make_u(fk_empty, 3);
        auto ok5 = obj_key(fk_empty, 5, false);

        std::vector<uint8_t> rgb(64 * 64 * 3);
        for (size_t i = 0; i < 64 * 64; ++i) { rgb[i*3+0] = 45; rgb[i*3+1] = 120; rgb[i*3+2] = 210; }
        auto z = zlib_compress(rgb.data(), rgb.size());
        enc_test::rc4(ok5.data(), ok5.size(), z.data(), z.size());

        const std::string pdf_ok = base + "/enc_r3_rc4_128.pdf";
        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << /XObject << /Im1 5 0 R >> >> >>");
        b.add_obj(4, "<< /Filter /Standard /V 2 /R 3 /Length 128 /P " + std::to_string(perm_p) +
                     " /O <" + enc_test::to_hex(owner_o, 32) + "> /U <" + enc_test::to_hex(u_empty.data(), 32) + "> >>");
        b.add_stream_obj(5, "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode", z);
        write_bytes(pdf_ok, b.build(1, "/Encrypt 4 0 R /ID [<" + id_hex + "> <" + id_hex + ">]"));

        auto dec = provider.decode_image(pdf_ok, 5, 0, 0);
        assert(dec && dec.width == 64 && dec.height == 64);
        assert(dec.rgb[0] == 45 && dec.rgb[1] == 120 && dec.rgb[2] == 210);

        // Same structure with non-empty user password "secret" -> MUST fail cleanly!
        auto fk_pw = derive_legacy_key("secret", 3, 16);
        auto u_pw = make_u(fk_pw, 3);
        const std::string pdf_pw = base + "/enc_r3_user_pw.pdf";
        SimplePdfBuilder b2;
        b2.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b2.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b2.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << /XObject << /Im1 5 0 R >> >> >>");
        b2.add_obj(4, "<< /Filter /Standard /V 2 /R 3 /Length 128 /P " + std::to_string(perm_p) +
                      " /O <" + enc_test::to_hex(owner_o, 32) + "> /U <" + enc_test::to_hex(u_pw.data(), 32) + "> >>");
        b2.add_stream_obj(5, "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode", z);
        write_bytes(pdf_pw, b2.build(1, "/Encrypt 4 0 R /ID [<" + id_hex + "> <" + id_hex + ">]"));

        std::vector<PdfImageDescriptor> list;
        std::string err;
        assert(!provider.list_images(pdf_pw, list, 64, &err));
        assert(err.find("password") != std::string::npos);
    }

    // 3. V4/R4 AES-128-CBC empty-password PDF
    {
        const std::string pdf_path = base + "/enc_r4_aes128.pdf";
        auto fk = derive_legacy_key("", 4, 16);
        auto u = make_u(fk, 4);
        auto ok5 = obj_key(fk, 5, true);

        std::vector<uint8_t> rgb(64 * 64 * 3);
        for (size_t i = 0; i < 64 * 64; ++i) { rgb[i*3+0] = 200; rgb[i*3+1] = 75; rgb[i*3+2] = 15; }
        auto z = zlib_compress(rgb.data(), rgb.size());
        const uint8_t iv[16] = {9,8,7,6,5,4,3,2,1,0,15,14,13,12,11,10};
        auto ct = enc_test::aes_cbc_encrypt(ok5.data(), 16, iv, z, true);
        std::vector<uint8_t> stm(iv, iv + 16);
        stm.insert(stm.end(), ct.begin(), ct.end());

        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << /XObject << /Im1 5 0 R >> >> >>");
        b.add_obj(4, "<< /Filter /Standard /V 4 /R 4 /Length 128 /P " + std::to_string(perm_p) +
                     " /CF << /StdCF << /CFM /AESV2 /Length 16 >> >> /StmF /StdCF /StrF /StdCF "
                     " /O <" + enc_test::to_hex(owner_o, 32) + "> /U <" + enc_test::to_hex(u.data(), 32) + "> >>");
        b.add_stream_obj(5, "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode", stm);
        write_bytes(pdf_path, b.build(1, "/Encrypt 4 0 R /ID [<" + id_hex + "> <" + id_hex + ">]"));

        auto dec = provider.decode_image(pdf_path, 5, 0, 0);
        assert(dec && dec.width == 64 && dec.height == 64);
        assert(dec.rgb[0] == 200 && dec.rgb[1] == 75 && dec.rgb[2] == 15);
    }

    // 4. V5/R5 AES-256-CBC empty-password PDF
    {
        const std::string pdf_path = base + "/enc_r5_aes256.pdf";
        std::vector<uint8_t> fk(32);
        for (size_t i = 0; i < 32; ++i) fk[i] = uint8_t(0xA0 + i);
        const uint8_t val_salt[8] = {1,3,5,7,9,11,13,15};
        const uint8_t key_salt[8] = {2,4,6,8,10,12,14,16};
        auto u_hash = enc_test::sha256(val_salt, 8);
        std::vector<uint8_t> u48(u_hash.begin(), u_hash.end());
        u48.insert(u48.end(), val_salt, val_salt + 8);
        u48.insert(u48.end(), key_salt, key_salt + 8);

        auto wrap_key = enc_test::sha256(key_salt, 8);
        const uint8_t zero_iv[16] = {};
        auto ue = enc_test::aes_cbc_encrypt(wrap_key.data(), 32, zero_iv, fk, false);

        std::vector<uint8_t> rgb(64 * 64 * 3);
        for (size_t i = 0; i < 64 * 64; ++i) { rgb[i*3+0] = 88; rgb[i*3+1] = 177; rgb[i*3+2] = 66; }
        auto z = zlib_compress(rgb.data(), rgb.size());
        const uint8_t iv[16] = {16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1};
        auto ct = enc_test::aes_cbc_encrypt(fk.data(), 32, iv, z, true);
        std::vector<uint8_t> stm(iv, iv + 16);
        stm.insert(stm.end(), ct.begin(), ct.end());

        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << /XObject << /Im1 5 0 R >> >> >>");
        b.add_obj(4, "<< /Filter /Standard /V 5 /R 5 /Length 256 /P " + std::to_string(perm_p) +
                     " /CF << /StdCF << /CFM /AESV3 /Length 32 >> >> /StmF /StdCF /StrF /StdCF "
                     " /O <" + enc_test::to_hex(owner_o, 32) + "> /U <" + enc_test::to_hex(u48.data(), 48) +
                     "> /UE <" + enc_test::to_hex(ue.data(), 32) + "> >>");
        b.add_stream_obj(5, "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode", stm);
        write_bytes(pdf_path, b.build(1, "/Encrypt 4 0 R /ID [<" + id_hex + "> <" + id_hex + ">]"));

        auto dec = provider.decode_image(pdf_path, 5, 0, 0);
        assert(dec && dec.width == 64 && dec.height == 64);
        assert(dec.rgb[0] == 88 && dec.rgb[1] == 177 && dec.rgb[2] == 66);
    }

    std::cout << "[PASS] empty-password encrypted PDFs (R2 RC4-40, R3 RC4-128, R4 AES-128, R5 AES-256, password rejection)\n";
}

void test_streaming_large_ccitt_and_jbig2(const std::string& base) {
    const auto& provider = default_pdf_image_provider();

    // 1. Synthetic >32 MP 1-bit CCITT Group 4 PDF image (4096 x 8192 = 33.55 MP).
    // Top half black (0xFF in PHOTOMETRIC_MINISWHITE), bottom half white (0x00).
    {
        constexpr int W = 4096;
        constexpr int H = 8192;
        constexpr size_t ROW_BYTES = W / 8;
        std::vector<uint8_t> packed(static_cast<size_t>(H) * ROW_BYTES, 0x00);
        std::fill(packed.begin(), packed.begin() + static_cast<size_t>(H / 2) * ROW_BYTES, 0xFF);
        const auto g4 = make_ccitt_g4_strip(W, H, packed);

        const std::string pdf_path = normalize_path(base + "/large_ccitt_33mp.pdf");
        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << /Im0 4 0 R >> >> >>");
        b.add_stream_obj(4,
            "/Type /XObject /Subtype /Image /Width 4096 /Height 8192 /ColorSpace /DeviceGray "
            "/BitsPerComponent 1 /Filter /CCITTFaxDecode "
            "/DecodeParms << /K -1 /Columns 4096 /Rows 8192 /BlackIs1 false >>",
            g4);
        write_bytes(pdf_path, b.build(1));

        const std::string vpath = make_virtual_pdf_path(pdf_path, 1, 4, "png");
        const ImageProbe probe = probe_image(vpath);
        assert(probe && probe.width == W && probe.height == H && probe.supports_tiles);

        // Downsampled thumbnail decode must succeed cleanly (no TOO_LARGE) with bounded memory!
        const DecodeResult thumb = decode_image(vpath, 256, 256);
        assert(thumb && thumb.status == DecodeStatus::READY);
        assert(thumb.width == 128 && thumb.height == 256);
        // Top rows dark, bottom rows bright
        assert(thumb.rgb[0] < 16);
        assert(thumb.rgb[static_cast<size_t>(thumb.height - 1) * thumb.width * 3] > 240);

        // Fast stream hash must succeed without full-res decode
        std::string h1, h2;
        assert(compute_file_hash(vpath, h1) && !h1.empty());
        assert(compute_file_hash(vpath, h2) && h1 == h2);

        // Streaming scanlines must deliver all 8192 rows cleanly
        int sw = 0, sh = 0, rows_seen = 0;
        uint8_t top_px = 128, bot_px = 128;
        assert(provider.stream_image_rows(pdf_path, 4, sw, sh, [&](int y, const uint8_t* rgb_row) {
            ++rows_seen;
            if (y == 0) top_px = rgb_row[0];
            if (y == H - 1) bot_px = rgb_row[0];
            return true;
        }));
        assert(sw == W && sh == H && rows_seen == H);
        assert(top_px == 0 && bot_px == 255);
    }

#ifdef PICEXPLORE_HAVE_JBIG2
    // 2. Synthetic embedded JBIG2Decode PDF image (PageInfo + Immediate Generic Region MMR)
    {
        auto push_be32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
            v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
            v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
            v.push_back(static_cast<uint8_t>(x & 0xFF));
        };
        auto push_be16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
            v.push_back(static_cast<uint8_t>(x & 0xFF));
        };

        // 64x32 solid black MMR (CCITT G4) region
        std::vector<uint8_t> black_rect(32 * 8, 0xFF);
        const auto mmr = make_ccitt_g4_strip(64, 32, black_rect);

        std::vector<uint8_t> jbig2;
        // Segment 0: Page Information (type 48), 64x64 default white
        push_be32(jbig2, 0);          // seg_num
        jbig2.push_back(48);          // flags: type=48
        jbig2.push_back(0);           // referred-to count = 0
        jbig2.push_back(1);           // page association = 1
        push_be32(jbig2, 19);         // data length = 19
        push_be32(jbig2, 64);         // page width
        push_be32(jbig2, 64);         // page height
        push_be32(jbig2, 0);          // x res
        push_be32(jbig2, 0);          // y res
        jbig2.push_back(0x00);        // flags (default pixel = 0 = white)
        push_be16(jbig2, 0);          // striping = 0

        // Segment 1: Immediate Generic Region (type 38), 64x32 at (0,0), MMR=1
        push_be32(jbig2, 1);
        jbig2.push_back(38);
        jbig2.push_back(0);
        jbig2.push_back(1);
        push_be32(jbig2, static_cast<uint32_t>(18 + mmr.size()));
        push_be32(jbig2, 64);         // region width
        push_be32(jbig2, 32);         // region height
        push_be32(jbig2, 0);          // region x
        push_be32(jbig2, 0);          // region y
        jbig2.push_back(0x00);        // comb op = OR
        jbig2.push_back(0x01);        // GBFLAG: MMR=1
        jbig2.insert(jbig2.end(), mmr.begin(), mmr.end());

        // Segment 2: End of Page (type 49)
        push_be32(jbig2, 2);
        jbig2.push_back(49);
        jbig2.push_back(0);
        jbig2.push_back(1);
        push_be32(jbig2, 0);

        const std::string pdf_path = normalize_path(base + "/jbig2_test.pdf");
        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << /XObject << /Im0 4 0 R /Im1 5 0 R >> >> >>");
        b.add_stream_obj(4,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceGray "
            "/BitsPerComponent 1 /Filter /JBIG2Decode",
            jbig2);
        b.add_stream_obj(5,
            "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceGray "
            "/BitsPerComponent 1 /Decode [1 0] /Filter /JBIG2Decode",
            jbig2);
        write_bytes(pdf_path, b.build(1));

        std::vector<PdfImageDescriptor> list;
        assert(provider.list_images(pdf_path, list, 64));
        assert(list.size() == 2);
        assert(list[0].filter == "JBIG2Decode" && PdfImageProvider::supports_streaming(list[0]));

        // Normal polarity: top half black (0), bottom half white (255)
        auto dec = provider.decode_image(pdf_path, 4, 0, 0);
        assert(dec && dec.width == 64 && dec.height == 64);
        assert(dec.rgb[0] == 0 && dec.rgb[1] == 0 && dec.rgb[2] == 0);
        assert(dec.rgb[(63 * 64 + 32) * 3] == 255);

        // Downscaled box-average thumbnail
        auto thumb = provider.decode_image(pdf_path, 4, 32, 32);
        assert(thumb && thumb.width == 32 && thumb.height == 32);
        assert(thumb.rgb[0] == 0);
        assert(thumb.rgb[(31 * 32 + 16) * 3] == 255);

        // Streaming scanlines
        int sw = 0, sh = 0, rows_seen = 0;
        assert(provider.stream_image_rows(pdf_path, 4, sw, sh, [&](int y, const uint8_t* row) {
            ++rows_seen;
            if (y < 32) assert(row[0] == 0);
            else assert(row[0] == 255);
            return true;
        }));
        assert(sw == 64 && sh == 64 && rows_seen == 64);

        // Inverted /Decode [1 0]: top half white (255), bottom half black (0)
        auto inv = provider.decode_image(pdf_path, 5, 0, 0);
        assert(inv && inv.width == 64 && inv.height == 64);
        assert(inv.rgb[0] == 255);
        assert(inv.rgb[(63 * 64 + 32) * 3] == 0);
    }
#endif

#ifdef PICEXPLORE_HAVE_OPENJPEG
    // JPXDecode (JPEG 2000) wavelet cp_reduce thumbnail + banded opj_set_decode_area streaming
    {
        const int JW = 600, JH = 520;
        opj_image_cmptparm_t cmpt[3]{};
        for (int c = 0; c < 3; ++c) {
            cmpt[c].dx = 1; cmpt[c].dy = 1;
            cmpt[c].w = JW; cmpt[c].h = JH;
            cmpt[c].prec = 8; cmpt[c].sgnd = 0;
        }
        opj_image_t* jimg = opj_image_create(3, cmpt, OPJ_CLRSPC_SRGB);
        assert(jimg != nullptr);
        jimg->x0 = 0; jimg->y0 = 0; jimg->x1 = JW; jimg->y1 = JH;
        for (int y = 0; y < JH; ++y) {
            const bool top = (y < JH / 2);
            for (int x = 0; x < JW; ++x) {
                const size_t idx = static_cast<size_t>(y) * JW + x;
                jimg->comps[0].data[idx] = top ? 220 : 30;
                jimg->comps[1].data[idx] = top ? 40  : 210;
                jimg->comps[2].data[idx] = top ? 30  : 220;
            }
        }
        std::vector<uint8_t> jp2_bytes;
        struct EncBuf { std::vector<uint8_t>* out; size_t pos = 0; } eb{&jp2_bytes, 0};
        opj_stream_t* st = opj_stream_default_create(OPJ_FALSE);
        opj_stream_set_user_data(st, &eb, nullptr);
        opj_stream_set_write_function(st, [](void* p, OPJ_SIZE_T n, void* ud) -> OPJ_SIZE_T {
            auto* b = static_cast<EncBuf*>(ud);
            if (b->pos + n > b->out->size()) b->out->resize(b->pos + n);
            std::memcpy(b->out->data() + b->pos, p, n);
            b->pos += n;
            return n;
        });
        opj_stream_set_skip_function(st, [](OPJ_OFF_T n, void* ud) -> OPJ_OFF_T {
            auto* b = static_cast<EncBuf*>(ud);
            b->pos = static_cast<size_t>(std::max<OPJ_OFF_T>(0, static_cast<OPJ_OFF_T>(b->pos) + n));
            return n;
        });
        opj_stream_set_seek_function(st, [](OPJ_OFF_T n, void* ud) -> OPJ_BOOL {
            auto* b = static_cast<EncBuf*>(ud);
            if (n < 0) return OPJ_FALSE;
            b->pos = static_cast<size_t>(n);
            return OPJ_TRUE;
        });
        opj_codec_t* enc = opj_create_compress(OPJ_CODEC_JP2);
        opj_cparameters_t cp{};
        opj_set_default_encoder_parameters(&cp);
        cp.numresolution = 5;
        assert(opj_setup_encoder(enc, &cp, jimg));
        assert(opj_start_compress(enc, jimg, st));
        assert(opj_encode(enc, st));
        assert(opj_end_compress(enc, st));
        opj_destroy_codec(enc);
        opj_stream_destroy(st);
        opj_image_destroy(jimg);
        assert(!jp2_bytes.empty());

        const std::string jpx_pdf = normalize_path(base + "/jpx_stream.pdf");
        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 520] /Resources << /XObject << /Im0 4 0 R >> >> >>");
        b.add_stream_obj(4,
            "/Type /XObject /Subtype /Image /Width 600 /Height 520 /ColorSpace /DeviceRGB "
            "/BitsPerComponent 8 /Filter /JPXDecode",
            jp2_bytes);
        write_bytes(jpx_pdf, b.build(1));

        std::vector<PdfImageDescriptor> list;
        assert(provider.list_images(jpx_pdf, list, 64));
        assert(list.size() == 1 && list[0].filter == "JPXDecode");
        assert(PdfImageProvider::supports_streaming(list[0]));

        // Reduced-resolution wavelet thumbnail decode
        auto thumb = provider.decode_image(jpx_pdf, 4, 150, 130);
        assert(thumb && thumb.width <= 150 && thumb.height <= 130);
        assert(thumb.rgb[(10 * thumb.width + thumb.width / 2) * 3 + 0] > 180);
        assert(thumb.rgb[((thumb.height - 10) * thumb.width + thumb.width / 2) * 3 + 2] > 180);

        // Banded streaming rows across 3 256-row bands
        int sw = 0, sh = 0, rows_seen = 0;
        assert(provider.stream_image_rows(jpx_pdf, 4, sw, sh, [&](int y, const uint8_t* row) {
            ++rows_seen;
            if (y == 10) assert(row[300 * 3 + 0] > 180 && row[300 * 3 + 2] < 80);
            if (y == 500) assert(row[300 * 3 + 2] > 180 && row[300 * 3 + 0] < 80);
            return true;
        }));
        assert(sw == JW && sh == JH && rows_seen == JH);
    }
#endif

    // Cancellation token stops list_images() cleanly without poisoning subsequent calls
    {
        const std::string cancel_pdf = normalize_path(base + "/cancel_list.pdf");
        SimplePdfBuilder b;
        std::string kids;
        int next_obj = 3;
        std::vector<uint8_t> raw_img(64 * 64 * 3, 180);
        for (int p = 0; p < 50; ++p) {
            const int page_obj = next_obj++;
            const int img_obj = next_obj++;
            kids += std::to_string(page_obj) + " 0 R ";
            b.add_obj(page_obj,
                "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 64 64] "
                "/Resources << /XObject << /Im0 " + std::to_string(img_obj) + " 0 R >> >> >>");
            b.add_stream_obj(img_obj,
                "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8",
                raw_img);
        }
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [ " + kids + "] /Count 50 >>");
        write_bytes(cancel_pdf, b.build(1));

        std::atomic<bool> cancel_now{true};
        std::vector<PdfImageDescriptor> cancelled_list;
        std::string err;
        assert(!provider.list_images(cancel_pdf, cancelled_list, 64, &err, &cancel_now));
        assert(cancelled_list.empty());
        assert(err == "Cancelled");

        // Subsequent non-cancelled call on the same PDF still succeeds completely.
        std::atomic<bool> cancel_off{false};
        std::vector<PdfImageDescriptor> full_list;
        err.clear();
        assert(provider.list_images(cancel_pdf, full_list, 64, &err, &cancel_off));
        assert(full_list.size() == 50);
    }

    std::cout << "[PASS] streaming >32MP CCITT PDF thumbnail + streaming rows + JBIG2Decode\n";
}

void test_pdf_mosaic_reassembly(const std::string& base) {
    const auto& provider = default_pdf_image_provider();

    // 1. 2x2 touching 64x48 color tiles at 72 DPI => reassembles into one 128x96 mosaic
    {
        const std::string pdf_path = normalize_path(base + "/mosaic_2x2.pdf");
        auto make_rgb = [](uint8_t r, uint8_t g, uint8_t b) {
            std::vector<uint8_t> px(64 * 48 * 3);
            for (size_t i = 0; i < 64 * 48; ++i) {
                px[i * 3 + 0] = r; px[i * 3 + 1] = g; px[i * 3 + 2] = b;
            }
            return px;
        };
        // PDF Y grows upward: top row is y=48..96, bottom row is y=0..48.
        const std::string content_str =
            "q 64 0 0 48 0 48 cm /ImTL Do Q\n"
            "q 64 0 0 48 64 48 cm /ImTR Do Q\n"
            "q 64 0 0 48 0 0 cm /ImBL Do Q\n"
            "q 64 0 0 48 64 0 cm /ImBR Do Q\n";
        std::vector<uint8_t> content(content_str.begin(), content_str.end());

        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3,
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 128 96] /Contents 4 0 R "
            "/Resources << /XObject << /ImTL 5 0 R /ImTR 6 0 R /ImBL 7 0 R /ImBR 8 0 R >> >> >>");
        b.add_stream_obj(4, "", content);
        b.add_stream_obj(5, "/Type /XObject /Subtype /Image /Width 64 /Height 48 /ColorSpace /DeviceRGB /BitsPerComponent 8", make_rgb(240, 20, 20));
        b.add_stream_obj(6, "/Type /XObject /Subtype /Image /Width 64 /Height 48 /ColorSpace /DeviceRGB /BitsPerComponent 8", make_rgb(20, 220, 20));
        b.add_stream_obj(7, "/Type /XObject /Subtype /Image /Width 64 /Height 48 /ColorSpace /DeviceRGB /BitsPerComponent 8", make_rgb(20, 40, 240));
        b.add_stream_obj(8, "/Type /XObject /Subtype /Image /Width 64 /Height 48 /ColorSpace /DeviceRGB /BitsPerComponent 8", make_rgb(230, 220, 20));
        write_bytes(pdf_path, b.build(1));

        std::vector<PdfImageDescriptor> list;
        assert(provider.list_images(pdf_path, list, 64));
        assert(list.size() == 1);
        const auto& m = list[0];
        assert(is_pdf_mosaic_id(m.obj_num));
        assert(m.page == 1 && m.width == 128 && m.height == 96);
        assert(m.filter == "Mosaic" && PdfImageProvider::supports_streaming(m));

        // Virtual path round-trip for mosaic IDs
        const std::string vpath = make_virtual_pdf_path(pdf_path, m.page, m.obj_num, m.ext);
        assert(vpath.find("p0001_mosaic01.png") != std::string::npos);
        const auto vp = parse_virtual_image_path(vpath);
        assert(vp.is_virtual && vp.kind == ContainerKind::Pdf && vp.page == 1 && vp.obj_num == m.obj_num);

        // Full decode checks exact quadrant layout (top-down RGB)
        auto dec = provider.decode_image(pdf_path, m.obj_num, 0, 0);
        assert(dec && dec.width == 128 && dec.height == 96);
        auto px_at = [&](int x, int y) {
            return &dec.rgb[(static_cast<size_t>(y) * dec.width + x) * 3];
        };
        assert(px_at(16, 16)[0] > 200 && px_at(16, 16)[1] < 50);   // TL = Red
        assert(px_at(96, 16)[1] > 200 && px_at(96, 16)[0] < 50);   // TR = Green
        assert(px_at(16, 72)[2] > 200 && px_at(16, 72)[0] < 50);   // BL = Blue
        assert(px_at(96, 72)[0] > 200 && px_at(96, 72)[1] > 200 && px_at(96, 72)[2] < 50); // BR = Yellow

        // Downscaled thumbnail decode
        auto thumb = provider.decode_image(pdf_path, m.obj_num, 64, 48);
        assert(thumb && thumb.width == 64 && thumb.height == 48);
        assert(thumb.rgb[(8 * 64 + 8) * 3 + 0] > 200);

        // Streaming rows (TileManager path)
        int sw = 0, sh = 0, rows_seen = 0;
        assert(provider.stream_image_rows(pdf_path, m.obj_num, sw, sh, [&](int y, const uint8_t* row) {
            ++rows_seen;
            if (y == 16) assert(row[16 * 3 + 0] > 200 && row[96 * 3 + 1] > 200);
            if (y == 72) assert(row[16 * 3 + 2] > 200 && row[96 * 3 + 0] > 200);
            return true;
        }));
        assert(sw == 128 && sh == 96 && rows_seen == 96);

        // Deterministic hash + extract to PNG
        std::string h1, h2;
        assert(provider.compute_image_hash(pdf_path, m.obj_num, h1));
        assert(provider.compute_image_hash(pdf_path, m.obj_num, h2));
        assert(!h1.empty() && h1 == h2);
        auto ext = provider.extract_image(pdf_path, m.obj_num);
        assert(ext && ext.ext == "png" && ext.width == 128 && ext.height == 96);

        // Cold decode on a copy (PdfIndexCache cold, no prior list_images call)
        const std::string cold_copy = normalize_path(base + "/mosaic_2x2_cold.pdf");
        fs::copy_file(pdf_path, cold_copy);
        PdfImageDescriptor cold_desc;
        assert(provider.probe_image(cold_copy, m.obj_num, cold_desc));
        assert(cold_desc.width == 128 && cold_desc.height == 96);
        auto cold_dec = provider.decode_image(cold_copy, m.obj_num, 64, 48);
        assert(cold_dec && cold_dec.width == 64 && cold_dec.height == 48);
    }

    // 2. Spaced 2x2 photo contact sheet (30pt gaps, 8-bit RGB) must NOT be merged into a mosaic
    {
        const std::string sheet_pdf = normalize_path(base + "/contact_sheet.pdf");
        std::vector<uint8_t> px(64 * 64 * 3, 120);
        const std::string content_str =
            "q 64 0 0 64 10 120 cm /Im1 Do Q\n"
            "q 64 0 0 64 110 120 cm /Im2 Do Q\n"
            "q 64 0 0 64 10 20 cm /Im3 Do Q\n"
            "q 64 0 0 64 110 20 cm /Im4 Do Q\n";
        std::vector<uint8_t> content(content_str.begin(), content_str.end());

        SimplePdfBuilder b;
        b.add_obj(1, "<< /Type /Catalog /Pages 2 0 R >>");
        b.add_obj(2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add_obj(3,
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R "
            "/Resources << /XObject << /Im1 5 0 R /Im2 6 0 R /Im3 7 0 R /Im4 8 0 R >> >> >>");
        b.add_stream_obj(4, "", content);
        for (int obj = 5; obj <= 8; ++obj) {
            b.add_stream_obj(obj, "/Type /XObject /Subtype /Image /Width 64 /Height 64 /ColorSpace /DeviceRGB /BitsPerComponent 8", px);
        }
        write_bytes(sheet_pdf, b.build(1));

        std::vector<PdfImageDescriptor> list;
        assert(provider.list_images(sheet_pdf, list, 64));
        assert(list.size() == 4);
        for (const auto& d : list) {
            assert(!is_pdf_mosaic_id(d.obj_num));
        }
    }

    std::cout << "[PASS] PDF strip/2D mosaic reassembly + contact sheet preservation + cold decode\n";
}

} // namespace

int main() {
    char pattern[] = "/tmp/px-pdf-reader-XXXXXX";
    const char* tmp = mkdtemp(pattern);
    assert(tmp);
    const std::string base(tmp);

    test_virtual_path_roundtrip();
    test_pdfimg_roundtrip(base);
    test_synthetic_pdf_features(base);
    test_encrypted_pdfs(base);
    test_streaming_large_ccitt_and_jbig2(base);
    test_pdf_mosaic_reassembly(base);
    test_end_to_end_scanner_db_dedup_gc(base);

    fs::remove_all(base);
    std::cout << "All pdf_reader_test checks passed!\n";
    return 0;
}
