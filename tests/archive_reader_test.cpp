#include "archive_image_provider.h"
#include "database.h"
#include "lok_bridge.h"
#include "gui/scan_coordinator.h"
#include "gui/tile_manager.h"
#include "utils.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <png.h>
#include <string>
#include <thread>
#include <vector>
#include <zlib.h>

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
#include <archive.h>
#include <archive_entry.h>
#endif

namespace fs = std::filesystem;

namespace {

std::vector<uint8_t> make_solid_rgb(int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        rgb[i * 3 + 0] = r;
        rgb[i * 3 + 1] = g;
        rgb[i * 3 + 2] = b;
    }
    return rgb;
}

std::vector<uint8_t> make_png_bytes(int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    auto rgb = make_solid_rgb(w, h, r, g, b);
    std::vector<uint8_t> out;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    assert(png);
    png_infop info = png_create_info_struct(png);
    assert(info);
    assert(!setjmp(png_jmpbuf(png)));
    png_set_write_fn(png, &out,
                     [](png_structp p, png_bytep data, png_size_t len) {
                         auto* v = static_cast<std::vector<uint8_t>*>(png_get_io_ptr(p));
                         v->insert(v->end(), data, data + len);
                     },
                     [](png_structp) {});
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h),
                 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<png_bytep> rows(static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) rows[y] = rgb.data() + static_cast<size_t>(y) * w * 3;
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return out;
}

void write_bytes(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    assert(f.is_open());
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    assert(f.good());
}

// Minimal self-contained ZIP writer supporting both Store (0) and Deflate (8).
struct ZipWriter {
    struct Entry {
        std::string name;
        uint16_t method = 0;
        uint32_t crc = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_off = 0;
    };
    std::vector<uint8_t> buf;
    std::vector<Entry> entries;

    static void push16(std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    }
    static void push32(std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
    }

    void add(const std::string& name, const std::vector<uint8_t>& data, bool deflate) {
        Entry e;
        e.name = name;
        e.method = deflate ? 8 : 0;
        e.crc = static_cast<uint32_t>(crc32(0L, data.data(), static_cast<uInt>(data.size())));
        e.uncomp_size = static_cast<uint32_t>(data.size());
        e.local_off = static_cast<uint32_t>(buf.size());

        std::vector<uint8_t> payload;
        if (deflate) {
            z_stream zs{};
            assert(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
            payload.resize(deflateBound(&zs, static_cast<uLong>(data.size())));
            zs.next_in = const_cast<Bytef*>(data.data());
            zs.avail_in = static_cast<uInt>(data.size());
            zs.next_out = payload.data();
            zs.avail_out = static_cast<uInt>(payload.size());
            assert(::deflate(&zs, Z_FINISH) == Z_STREAM_END);
            payload.resize(zs.total_out);
            deflateEnd(&zs);
        } else {
            payload = data;
        }
        e.comp_size = static_cast<uint32_t>(payload.size());

        // Local file header
        push32(buf, 0x04034B50U);
        push16(buf, 20);
        push16(buf, 0);
        push16(buf, e.method);
        push16(buf, 0);
        push16(buf, 0);
        push32(buf, e.crc);
        push32(buf, e.comp_size);
        push32(buf, e.uncomp_size);
        push16(buf, static_cast<uint16_t>(name.size()));
        push16(buf, 0);
        buf.insert(buf.end(), name.begin(), name.end());
        buf.insert(buf.end(), payload.begin(), payload.end());
        entries.push_back(std::move(e));
    }

    std::vector<uint8_t> finish() {
        const uint32_t cd_off = static_cast<uint32_t>(buf.size());
        for (const auto& e : entries) {
            push32(buf, 0x02014B50U);
            push16(buf, 20);
            push16(buf, 20);
            push16(buf, 0);
            push16(buf, e.method);
            push16(buf, 0);
            push16(buf, 0);
            push32(buf, e.crc);
            push32(buf, e.comp_size);
            push32(buf, e.uncomp_size);
            push16(buf, static_cast<uint16_t>(e.name.size()));
            push16(buf, 0);
            push16(buf, 0);
            push16(buf, 0);
            push16(buf, 0);
            push32(buf, 0);
            push32(buf, e.local_off);
            buf.insert(buf.end(), e.name.begin(), e.name.end());
        }
        const uint32_t cd_size = static_cast<uint32_t>(buf.size()) - cd_off;
        push32(buf, 0x06054B50U);
        push16(buf, 0);
        push16(buf, 0);
        push16(buf, static_cast<uint16_t>(entries.size()));
        push16(buf, static_cast<uint16_t>(entries.size()));
        push32(buf, cd_size);
        push32(buf, cd_off);
        push16(buf, 0);
        return buf;
    }
};

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
void write_targz(const std::string& path,
                 const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
    struct archive* a = archive_write_new();
    assert(a);
    assert(archive_write_add_filter_gzip(a) == ARCHIVE_OK);
    assert(archive_write_set_format_pax_restricted(a) == ARCHIVE_OK);
    assert(archive_write_open_filename(a, path.c_str()) == ARCHIVE_OK);
    for (const auto& [name, data] : files) {
        struct archive_entry* e = archive_entry_new();
        assert(e);
        archive_entry_set_pathname(e, name.c_str());
        archive_entry_set_size(e, static_cast<la_int64_t>(data.size()));
        archive_entry_set_filetype(e, AE_IFREG);
        archive_entry_set_perm(e, 0644);
        assert(archive_write_header(a, e) == ARCHIVE_OK);
        if (!data.empty()) {
            assert(archive_write_data(a, data.data(), data.size()) == static_cast<la_ssize_t>(data.size()));
        }
        archive_entry_free(e);
    }
    assert(archive_write_close(a) == ARCHIVE_OK);
    archive_write_free(a);
}
#endif

void test_classification_and_virtual_paths() {
    assert(classify_container_file("/a/b/doc.pdf") == ContainerKind::Pdf);
    assert(classify_container_file("/a/b/doc.DOCX") == ContainerKind::OfficeZip);
    assert(classify_container_file("/a/b/slides.odp") == ContainerKind::OfficeZip);
    assert(classify_container_file("/a/b/book.epub") == ContainerKind::OfficeZip);
    assert(classify_container_file("/a/b/photos.zip") == ContainerKind::Archive);
    assert(classify_container_file("/a/b/comic.cbz") == ContainerKind::Archive);
    assert(!is_sequential_archive_file("/a/b/photos.zip"));
    assert(container_badge_label("/a/b/doc.pdf") == "PDF");
    assert(container_badge_label("/a/b/doc.docx") == "DOCX");
    assert(container_badge_label("/a/b/photos.zip") == "ZIP");
    assert(container_badge_label("/a/b/backup.tar.gz") == "TAR.GZ");
    assert(container_badge_label("/a/b/folder") == "DIR");

    // Roundtrip virtual Office & Archive paths
    const std::string v_docx = make_virtual_archive_path("/tmp/report.docx", "word/media/img1.jpg");
    auto vp1 = parse_virtual_image_path(v_docx);
    assert(vp1.is_virtual && vp1.kind == ContainerKind::OfficeZip);
    assert(vp1.container_path == "/tmp/report.docx");
    assert(vp1.member_path == "word/media/img1.jpg");
    assert(vp1.ext == "jpg");
    assert(is_image_file(v_docx));

    // Traversal must be rejected
    assert(!parse_virtual_image_path("/tmp/photos.zip/../escape.jpg").is_virtual);
    // Container folder itself is NOT a virtual image
    assert(!parse_virtual_image_path("/tmp/photos.zip").is_virtual);
    assert(!parse_virtual_image_path("/tmp/photos.zip/subdir").is_virtual);

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
    assert(classify_container_file("/a/b/photos.tar.gz") == ContainerKind::Archive);
    assert(is_sequential_archive_file("/a/b/photos.tar.gz"));
    const std::string v_tgz = make_virtual_archive_path("/tmp/photos.tar.gz", "2024/summer/pic.png");
    auto vp2 = parse_virtual_image_path(v_tgz);
    assert(vp2.is_virtual && vp2.kind == ContainerKind::Archive);
    assert(vp2.container_path == "/tmp/photos.tar.gz");
    assert(vp2.member_path == "2024/summer/pic.png");
    assert(vp2.ext == "png");
#endif

    std::cout << "[PASS] container classification and virtual paths\n";
}

void test_zip_office_and_libarchive(const std::string& base) {
    const auto& provider = default_archive_image_provider();
    const std::string dir = base + "/mixed";
    fs::create_directories(dir);

    // Shared JPEG bytes (for byte-for-byte deduplication check!)
    const auto red_rgb = make_solid_rgb(160, 120, 210, 40, 30);
    const auto shared_jpg = encode_jpeg(red_rgb.data(), 160, 120, 92);
    const auto blue_png = make_png_bytes(600, 560, 25, 115, 220);
    const auto green_png = make_png_bytes(96, 96, 40, 190, 70);

    const std::string standalone_jpg = normalize_path(dir + "/plain.jpg");
    write_bytes(standalone_jpg, shared_jpg);

    // 1. Build a .docx (ZIP Deflate + Store) with embedded shared_jpg + junk entry
    const std::string docx_path = normalize_path(dir + "/report.docx");
    {
        ZipWriter zw;
        std::vector<uint8_t> xml = {'<','w',':','d','o','c','/','>'};
        zw.add("word/document.xml", xml, true);
        zw.add("word/media/image1.jpg", shared_jpg, false); // Store
        zw.add("word/media/chart.png", green_png, true);    // Deflate
        zw.add("__MACOSX/._image1.jpg", shared_jpg, false); // Must be skipped!
        write_bytes(docx_path, zw.finish());
    }

    // 2. Build an .odt verifying Thumbnails/thumbnail.png is skipped while Pictures/* is kept
    const std::string odt_path = normalize_path(dir + "/notes.odt");
    {
        ZipWriter zw;
        zw.add("Pictures/diagram.png", green_png, true);
        zw.add("Thumbnails/thumbnail.png", green_png, true); // Must be skipped!
        write_bytes(odt_path, zw.finish());
    }

    // 3. Build a .zip with nested folders and a 600x560 PNG (for TileManager test!)
    const std::string zip_path = normalize_path(dir + "/album.zip");
    {
        ZipWriter zw;
        zw.add("day1/big_blue.png", blue_png, true);
        zw.add("day2/sub/red.jpg", shared_jpg, false);
        write_bytes(zip_path, zw.finish());
    }

    // Verify DOCX listing, byte-for-byte hash equality, probing, and decoding
    {
        std::vector<ArchiveImageDescriptor> imgs;
        assert(provider.list_images(docx_path, imgs));
        assert(imgs.size() == 2); // __MACOSX junk skipped!

        const std::string v_jpg = make_virtual_archive_path(docx_path, "word/media/image1.jpg");
        const std::string v_png = make_virtual_archive_path(docx_path, "word/media/chart.png");
        std::string h_disk, h_docx;
        assert(compute_file_hash(standalone_jpg, h_disk));
        assert(compute_file_hash(v_jpg, h_docx));
        assert(h_disk == h_docx);

        auto probe = probe_image(v_png);
        assert(probe && probe.width == 96 && probe.height == 96 && probe.supports_tiles);
        auto dec = decode_image(v_png, 0, 0);
        assert(dec && dec.width == 96 && dec.height == 96);
        assert(dec.rgb[0] == 40 && dec.rgb[1] == 190 && dec.rgb[2] == 70);
    }

    // Verify ODT skips Thumbnails/thumbnail.png
    {
        std::vector<ArchiveImageDescriptor> imgs;
        assert(provider.list_images(odt_path, imgs));
        assert(imgs.size() == 1);
        assert(imgs[0].member_path == "Pictures/diagram.png");
    }

    // Verify TileManager pyramid generation on an image inside a ZIP archive!
    {
        const std::string v_big = make_virtual_archive_path(zip_path, "day1/big_blue.png");
        std::string h_big;
        assert(compute_file_hash(v_big, h_big));

        moodycamel::ConcurrentQueue<UpdateEvent> q;
        TileManager tm(q, 1);
        tm.init(base + "/tiles_zip");
        tm.request_tiles(1, v_big, h_big, 1, 1);
        bool ready = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (!ready && std::chrono::steady_clock::now() < deadline) {
            UpdateEvent ev;
            while (q.try_dequeue(ev)) {
                assert(ev.type != UpdateEvent::Type::FULL_RES_FAILED);
                if (ev.type == UpdateEvent::Type::TILES_READY) ready = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(ready && tm.are_tiles_ready(h_big));
        assert(tm.max_zoom_level(h_big) == 1);
        std::shared_ptr<const TileManager::Tile> t;
        for (int i = 0; i < 100 && !t; ++i) {
            t = tm.get_tile(h_big, 0, 0, 1);
            if (!t) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(t && t->width == 300 && t->height == 280);
        assert(std::abs(int(t->rgb[0]) - 25) <= 6);
        assert(std::abs(int(t->rgb[1]) - 115) <= 6);
        assert(std::abs(int(t->rgb[2]) - 220) <= 6);
    }

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
    // 4. Build a .tar.gz with nested subdirectories and verify single-pass libarchive + priority!
    const std::string targz_path = normalize_path(dir + "/backup.tar.gz");
    write_targz(targz_path, {
        {"readme.txt", {'h','e','l','l','o'}},
        {"photos/2024/red_copy.jpg", shared_jpg},
        {"photos/2024/big_blue.png", blue_png}
    });

    {
        std::vector<ArchiveImageDescriptor> imgs;
        assert(provider.list_images(targz_path, imgs));
        assert(imgs.size() == 2);
        const std::string v_red = make_virtual_archive_path(targz_path, "photos/2024/red_copy.jpg");
        std::string h_disk, h_tgz;
        assert(compute_file_hash(standalone_jpg, h_disk));
        assert(compute_file_hash(v_red, h_tgz));
        assert(h_disk == h_tgz);

        auto dec = decode_image(v_red, 80, 80);
        assert(dec && dec.width == 80 && dec.height == 60);
        assert(std::abs(int(dec.rgb[0]) - 210) <= 10);
    }
#endif

    // 5. Verify ScanCoordinator 3-phase priority: plain.jpg FIRST, fast ZIP/Office SECOND, .tar.gz LAST!
    {
        const std::string db_path = base + "/scan_order.db";
        moodycamel::ConcurrentQueue<UpdateEvent> queue;
        ScanCoordinator scanner(dir, queue, db_path, 1);
        scanner.start();

        std::vector<std::string> discovered;
        bool done = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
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

        // Plain regular image MUST be discovered first!
        assert(!discovered.empty() && discovered[0] == standalone_jpg);

        // Verify strict priority: plain.jpg < Office docs < .zip < .tar.gz!
        size_t pos_plain = 0;
        size_t pos_doc_min = discovered.size(), pos_doc_max = 0;
        size_t pos_zip_min = discovered.size(), pos_zip_max = 0;
        size_t pos_seq_min = discovered.size();
        for (size_t i = 0; i < discovered.size(); ++i) {
            const auto vp = parse_virtual_image_path(discovered[i]);
            if (!vp.is_virtual) {
                pos_plain = i;
            } else if (vp.kind == ContainerKind::OfficeZip || vp.kind == ContainerKind::Pdf) {
                pos_doc_min = std::min(pos_doc_min, i);
                pos_doc_max = std::max(pos_doc_max, i);
            } else if (is_sequential_archive_file(vp.container_path)) {
                pos_seq_min = std::min(pos_seq_min, i);
            } else {
                pos_zip_min = std::min(pos_zip_min, i);
                pos_zip_max = std::max(pos_zip_max, i);
            }
        }
        assert(pos_plain < pos_doc_min);
        assert(pos_doc_max < pos_zip_min); // Office/PDF docs strictly before generic .zip!
#ifdef PICEXPLORE_HAVE_LIBARCHIVE
        assert(pos_seq_min < discovered.size());
        assert(pos_zip_max < pos_seq_min); // Sequential .tar.gz strictly LAST!
#endif

        // Verify toggling include_archives=false hides .zip and .tar.gz while keeping plain + .docx + .odt
        moodycamel::ConcurrentQueue<UpdateEvent> q2;
        ScanCoordinator sc2(dir, q2, db_path, 2);
        sc2.set_include_archives(false);
        sc2.start();
        std::vector<std::string> no_arc;
        done = false;
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            UpdateEvent ev;
            while (q2.try_dequeue(ev)) {
                if (ev.type == UpdateEvent::Type::IMAGE_DISCOVERED) no_arc.push_back(ev.image.filepath);
                else if (ev.type == UpdateEvent::Type::SCAN_COMPLETE) done = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        sc2.stop();
        assert(done);
        // Expected: plain.jpg + 2 docx images + 1 odt image = 4
        assert(no_arc.size() == 4);
        for (const auto& p : no_arc) {
            const auto vp = parse_virtual_image_path(p);
            assert(!vp.is_virtual || vp.kind == ContainerKind::OfficeZip);
        }

        // Verify DatabaseManager garbage collection prunes deleted archive container records
        DatabaseManager db;
        assert(db.open(db_path));
        CachedArchiveContainer cached;
        assert(db.get_archive_container(zip_path, cached) && cached.images.size() == 2);
        fs::remove(zip_path);
        assert(db.garbage_collect("") >= 0);
        assert(!db.get_archive_container(zip_path, cached));
    }

    std::cout << "[PASS] ZIP/Office/libarchive extraction, dedup, tiling, 3-phase scan priority, toggles, and GC\n";
}

#ifdef PICEXPLORE_HAVE_LIBREOFFICEKIT
void test_legacy_lok_helper(const std::string& base) {
    if (!LokDocumentBridge::instance().is_available()) {
        std::cout << "[SKIP] picexplore-lok-helper / LibreOffice runtime not available on this host\n";
        return;
    }

    const std::string dir = base + "/lok_test";
    fs::create_directories(dir);

    // 1. Create a valid RTF containing an embedded 96x96 green PNG (\pict\pngblip)
    const auto green_png = make_png_bytes(96, 96, 40, 190, 70);
    std::string hex;
    hex.reserve(green_png.size() * 2);
    static const char* hd = "0123456789abcdef";
    for (uint8_t b : green_png) {
        hex.push_back(hd[(b >> 4) & 0xF]);
        hex.push_back(hd[b & 0xF]);
    }
    const std::string rtf_content = "{\\rtf1\\ansi{\\pict\\pngblip\\picw960\\pich960 " + hex + "}}";
    const std::string rtf_path = normalize_path(dir + "/embedded_pic.rtf");
    {
        std::ofstream f(rtf_path, std::ios::binary | std::ios::trunc);
        assert(f.is_open());
        f.write(rtf_content.data(), static_cast<std::streamsize>(rtf_content.size()));
        assert(f.good());
    }

    // 2. Also create a corrupt .doc to verify crash/error isolation
    const std::string bad_doc = normalize_path(dir + "/corrupt.doc");
    write_bytes(bad_doc, {'N','O','T','_','A','_','D','O','C',0,1,2,3});

    assert(classify_container_file(rtf_path) == ContainerKind::LegacyDoc);
    assert(is_office_container_file(rtf_path));
    assert(container_badge_label(rtf_path) == "RTF");

    const auto& provider = default_archive_image_provider();
    std::vector<ArchiveImageDescriptor> bad_imgs;
    // Corrupt doc must not crash the helper or fail subsequent valid docs
    (void)provider.list_images(bad_doc, bad_imgs);

    std::vector<ArchiveImageDescriptor> imgs;
    assert(provider.list_images(rtf_path, imgs));
    assert(imgs.size() == 1);

    const std::string vpath = make_virtual_archive_path(rtf_path, imgs[0].member_path);
    auto vp = parse_virtual_image_path(vpath);
    assert(vp.is_virtual && vp.kind == ContainerKind::LegacyDoc);
    assert(vp.container_path == rtf_path);

    auto dec = decode_image(vpath, 0, 0);
    assert(dec && dec.width == 96 && dec.height == 96);
    assert(std::abs(int(dec.rgb[0]) - 40) <= 2);
    assert(std::abs(int(dec.rgb[1]) - 190) <= 2);
    assert(std::abs(int(dec.rgb[2]) - 70) <= 2);

    // 3. Verify ScanCoordinator prioritizes LegacyDoc (.rtf) ahead of generic archives (.zip)
    const std::string zip_path = normalize_path(dir + "/later.zip");
    {
        ZipWriter zw;
        zw.add("img.png", green_png, true);
        write_bytes(zip_path, zw.finish());
    }
    const std::string db_path = base + "/lok_scan.db";
    moodycamel::ConcurrentQueue<UpdateEvent> q;
    ScanCoordinator sc(dir, q, db_path, 1);
    sc.start();
    std::vector<std::string> discovered;
    bool done = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!done && std::chrono::steady_clock::now() < deadline) {
        UpdateEvent ev;
        while (q.try_dequeue(ev)) {
            if (ev.type == UpdateEvent::Type::IMAGE_DISCOVERED) discovered.push_back(ev.image.filepath);
            else if (ev.type == UpdateEvent::Type::SCAN_COMPLETE) done = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    sc.stop();
    assert(done && discovered.size() == 2);
    assert(parse_virtual_image_path(discovered[0]).kind == ContainerKind::LegacyDoc);
    assert(parse_virtual_image_path(discovered[1]).kind == ContainerKind::Archive);

    LokDocumentBridge::instance().shutdown();
    std::cout << "[PASS] isolated persistent LibreOfficeKit helper (RTF extraction, corrupt doc resilience, priority)\n";
}
#endif

} // namespace

int main() {
    char pattern[] = "/tmp/px-arc-reader-XXXXXX";
    const char* tmp = mkdtemp(pattern);
    assert(tmp);
    const std::string base(tmp);

    test_classification_and_virtual_paths();
    test_zip_office_and_libarchive(base);
#ifdef PICEXPLORE_HAVE_LIBREOFFICEKIT
    test_legacy_lok_helper(base);
#endif

    fs::remove_all(base);
    std::cout << "All archive_reader_test checks passed!\n";
    return 0;
}
