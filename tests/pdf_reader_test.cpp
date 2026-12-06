#include "pdf_image_provider.h"
#include "database.h"
#include "utils.h"
#include "gui/scan_coordinator.h"
#include "gui/thumbnail_pipeline.h"
#include "gui/full_res_loader.h"
#include "pdfimg.hpp"

#include <cassert>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>
#include <zlib.h>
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

} // namespace

int main() {
    char pattern[] = "/tmp/px-pdf-reader-XXXXXX";
    const char* tmp = mkdtemp(pattern);
    assert(tmp);
    const std::string base(tmp);

    test_virtual_path_roundtrip();
    test_pdfimg_roundtrip(base);
    test_synthetic_pdf_features(base);
    test_end_to_end_scanner_db_dedup_gc(base);

    fs::remove_all(base);
    std::cout << "All pdf_reader_test checks passed!\n";
    return 0;
}
