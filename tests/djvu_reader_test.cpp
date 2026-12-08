#include "djvu_bzz.h"
#include "djvu_document.h"
#include "djvu_iff.h"
#include "djvu_image_reader.h"
#include "djvu_zp.h"
#include "gui/scan_coordinator.h"
#include "gui/tile_manager.h"
#include "utils.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

static bool cmd_exists(const char* name) {
    std::string cmd = std::string("command -v ") + name + " >/dev/null 2>&1";
    return std::system(cmd.c_str()) == 0;
}

static bool run_shell(const std::string& cmd) {
    return std::system(cmd.c_str()) == 0;
}

static bool load_ppm_raw(const std::string& path, int& w, int& h, std::vector<uint8_t>& rgb) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string magic;
    in >> magic;
    if (magic != "P6") return false;
    auto skip_ws_comments = [&]() {
        while (in) {
            int c = in.peek();
            if (c == '#') {
                std::string dummy;
                std::getline(in, dummy);
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                in.get();
            } else {
                break;
            }
        }
    };
    int maxv = 0;
    skip_ws_comments(); in >> w;
    skip_ws_comments(); in >> h;
    skip_ws_comments(); in >> maxv;
    in.get(); // single whitespace byte before binary payload
    if (w <= 0 || h <= 0 || maxv != 255) return false;
    rgb.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u);
    in.read(reinterpret_cast<char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    return in.gcount() == static_cast<std::streamsize>(rgb.size());
}

struct DiffStats {
    int max_diff = 0;
    double mae = 0.0;
    size_t diff_pixels = 0;
};

static DiffStats compare_rgb(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    assert(a.size() == b.size());
    DiffStats st;
    uint64_t sum = 0;
    const size_t n_px = a.size() / 3u;
    for (size_t i = 0; i < n_px; ++i) {
        int d0 = std::abs(int(a[i * 3 + 0]) - int(b[i * 3 + 0]));
        int d1 = std::abs(int(a[i * 3 + 1]) - int(b[i * 3 + 1]));
        int d2 = std::abs(int(a[i * 3 + 2]) - int(b[i * 3 + 2]));
        int md = std::max({d0, d1, d2});
        if (md > 0) ++st.diff_pixels;
        if (md > st.max_diff) st.max_diff = md;
        sum += static_cast<uint64_t>(d0 + d1 + d2);
    }
    st.mae = a.empty() ? 0.0 : static_cast<double>(sum) / static_cast<double>(a.size());
    return st;
}

static bool write_ppm(const std::string& path, int w, int h, const std::vector<uint8_t>& rgb) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out << "P6\n" << w << " " << h << "\n255\n";
    out.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    return static_cast<bool>(out);
}

static bool write_pgm(const std::string& path, int w, int h, const std::vector<uint8_t>& gray) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out << "P5\n" << w << " " << h << "\n255\n";
    out.write(reinterpret_cast<const char*>(gray.data()), static_cast<std::streamsize>(gray.size()));
    return static_cast<bool>(out);
}

static bool write_pbm(const std::string& path, int w, int h, const std::vector<uint8_t>& bits_01) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out << "P4\n" << w << " " << h << "\n";
    const int stride = (w + 7) / 8;
    std::vector<uint8_t> packed(static_cast<size_t>(stride) * static_cast<size_t>(h), 0u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (bits_01[static_cast<size_t>(y) * w + x]) {
                packed[static_cast<size_t>(y) * stride + (x >> 3)] |= static_cast<uint8_t>(0x80u >> (x & 7));
            }
        }
    }
    out.write(reinterpret_cast<const char*>(packed.data()), static_cast<std::streamsize>(packed.size()));
    return static_cast<bool>(out);
}

int main() {
    // 1. Unit tests for ZP, BZZ, IFF, INFO, FGbz, virtual path helpers
    {
        djvu::ZpDecoder zp;
        uint8_t one = 0;
        assert(!zp.init(nullptr, 0));
        assert(!zp.init(&one, 1));
        uint8_t six[6] = {};
        assert(zp.init(six, 6));
        assert(zp.is_exhausted());
        assert(zp.synthetic_bytes() == 0);

        std::vector<uint8_t> bzz_out;
        assert(!djvu::bzz_decode(nullptr, 0, bzz_out));
        assert(!djvu::bzz_decode(&one, 1, bzz_out));

        // INFO parsing (10-byte standard, 5-byte short, version>=50 rejection, rotations, gamma clamp)
        djvu::PageInfo info;
        const uint8_t info10[10] = {0x00, 0xB5, 0x00, 0xF0, 0x18, 0x00, 0x64, 0x00, 0x16, 0x00};
        assert(djvu::parse_info_chunk(info10, sizeof(info10), info));
        assert(info.width == 181 && info.height == 240 && info.dpi == 100);
        assert(std::fabs(info.gamma - 2.2f) < 0.01f && info.rotation == djvu::Rotation::None);

        const uint8_t info5[5] = {0x01, 0x00, 0x00, 0x80, 0x15};
        assert(djvu::parse_info_chunk(info5, sizeof(info5), info));
        assert(info.width == 256 && info.height == 128 && info.dpi == 300);

        const uint8_t info_v50[6] = {0x01, 0x00, 0x01, 0x00, 50, 0};
        assert(!djvu::parse_info_chunk(info_v50, sizeof(info_v50), info));

        uint8_t info_rot[10] = {0x00, 0x64, 0x00, 0xC8, 0x18, 0x00, 0x2C, 0x01, 0x00, 5};
        assert(djvu::parse_info_chunk(info_rot, sizeof(info_rot), info));
        assert(std::fabs(info.gamma - 0.3f) < 0.01f); // 0 -> clamped to 0.3
        assert(info.rotation == djvu::Rotation::Cw90);
        assert(info.display_width() == 200 && info.display_height() == 100);

        // FGbz raw palette parsing (BGR -> RGB)
        const uint8_t fgbz_raw[] = {0x00, 0x00, 0x02, 10, 20, 30, 40, 50, 60};
        djvu::FgbzPalette pal;
        assert(djvu::parse_fgbz_chunk(fgbz_raw, sizeof(fgbz_raw), pal));
        assert(pal.colors.size() == 2);
        assert(pal.colors[0].r == 30 && pal.colors[0].g == 20 && pal.colors[0].b == 10);
        assert(pal.colors[1].r == 60 && pal.colors[1].g == 50 && pal.colors[1].b == 40);

        // Container & virtual path classification
        assert(classify_container_file("/tmp/book.djvu") == ContainerKind::Djvu);
        assert(classify_container_file("/tmp/BOOK.DJV") == ContainerKind::Djvu);
        assert(is_djvu_file("/tmp/book.djvu"));
        const std::string vp_str = make_virtual_djvu_path("/tmp/book.djvu", 12);
        assert(vp_str == "/tmp/book.djvu/p0012.djvu");
        const auto vp = parse_virtual_image_path(vp_str);
        assert(vp.is_virtual && vp.kind == ContainerKind::Djvu &&
               vp.container_path == "/tmp/book.djvu" && vp.page == 12 && vp.ext == "djvu");
    }

    // 2. Differential tests against reference DjVu tools (ddjvu, c44, cjb2, cpaldjvu, djvm)
    if (!cmd_exists("ddjvu") || !cmd_exists("c44") || !cmd_exists("cjb2") ||
        !cmd_exists("cpaldjvu") || !cmd_exists("djvm")) {
        std::cout << "Skipping differential ddjvu tests (djvulibre tools not installed).\n";
        return 0;
    }

    char pattern[] = "/tmp/px-djvu-XXXXXX";
    const std::string root = mkdtemp(pattern);

    // --- Test A: IW44 Color Photo (c44 multi-slice progressive) ---
    const std::string color_djvu = root + "/color_iw44.djvu";
    {
        const int W = 256, H = 192;
        std::vector<uint8_t> px(static_cast<size_t>(W) * H * 3u);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const size_t i = (static_cast<size_t>(y) * W + x) * 3u;
                px[i + 0] = static_cast<uint8_t>((x * 255) / (W - 1));
                px[i + 1] = static_cast<uint8_t>((y * 255) / (H - 1));
                px[i + 2] = static_cast<uint8_t>(((x ^ y) & 0x3F) * 4);
                if (x >= 40 && x < 110 && y >= 30 && y < 90) {
                    px[i + 0] = 230; px[i + 1] = 40; px[i + 2] = 30;
                }
            }
        }
        const std::string src_ppm = root + "/color_src.ppm";
        const std::string ref_ppm = root + "/color_ref.ppm";
        assert(write_ppm(src_ppm, W, H, px));
        assert(run_shell("c44 -slice 74+15+10 '" + src_ppm + "' '" + color_djvu + "'"));
        assert(run_shell("ddjvu -format=ppm '" + color_djvu + "' '" + ref_ppm + "'"));

        int rw = 0, rh = 0;
        std::vector<uint8_t> ref_rgb;
        assert(load_ppm_raw(ref_ppm, rw, rh, ref_rgb));
        assert(rw == W && rh == H);

        const auto pr = probe_image(color_djvu);
        assert(pr && pr.format == ImageFormat::DJVU && pr.width == W && pr.height == H);
        auto dec = decode_image(color_djvu);
        assert(dec && dec.width == W && dec.height == H);
        const auto diff = compare_rgb(dec.rgb, ref_rgb);
        std::cout << "[IW44 Color] max_diff=" << diff.max_diff << " mae=" << diff.mae
                  << " diff_px=" << diff.diff_pixels << "\n";
        assert(diff.max_diff <= 1 && diff.mae < 0.05);

        // Also test memory decode and scaled thumbnail decode
        std::vector<uint8_t> fbytes;
        std::string fhash;
        assert(read_and_hash_image_bytes(color_djvu, fbytes, fhash));
        auto mdec = decode_image_memory(fbytes.data(), fbytes.size(), "djvu", 96, 96);
        assert(mdec && mdec.width <= 96 && mdec.height <= 96 && mdec.width > mdec.height);
    }

    // --- Test B: IW44 Grayscale Photo (c44 BM44) ---
    const std::string gray_djvu = root + "/gray_iw44.djvu";
    {
        const int W = 200, H = 150;
        std::vector<uint8_t> gray(static_cast<size_t>(W) * H);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                gray[static_cast<size_t>(y) * W + x] = static_cast<uint8_t>((x * 180 / W) + (y * 70 / H));
            }
        }
        const std::string src_pgm = root + "/gray_src.pgm";
        const std::string ref_ppm = root + "/gray_ref.ppm";
        assert(write_pgm(src_pgm, W, H, gray));
        assert(run_shell("c44 '" + src_pgm + "' '" + gray_djvu + "'"));
        assert(run_shell("ddjvu -format=ppm '" + gray_djvu + "' '" + ref_ppm + "'"));

        int rw = 0, rh = 0;
        std::vector<uint8_t> ref_rgb;
        assert(load_ppm_raw(ref_ppm, rw, rh, ref_rgb));
        auto dec = decode_image(gray_djvu);
        assert(dec && dec.width == W && dec.height == H);
        const auto diff = compare_rgb(dec.rgb, ref_rgb);
        std::cout << "[IW44 Gray]  max_diff=" << diff.max_diff << " mae=" << diff.mae
                  << " diff_px=" << diff.diff_pixels << "\n";
        assert(diff.max_diff <= 1 && diff.mae < 0.05);
    }

    // --- Test C & D: JB2 Bitonal (Lossless & Lossy with Refinement) ---
    const std::string jb2_lossless = root + "/jb2_lossless.djvu";
    const std::string jb2_lossy = root + "/jb2_lossy.djvu";
    {
        const int W = 320, H = 200;
        std::vector<uint8_t> bits(static_cast<size_t>(W) * H, 0u);
        // Draw repeated letter-like glyphs across 4 lines so cjb2 builds a symbol dictionary + refinements
        auto draw_glyph = [&](int gx, int gy, int variant) {
            for (int y = 0; y < 18; ++y) {
                for (int x = 0; x < 12; ++x) {
                    bool ink = (x == 0 || x == 1 || y == 0 || y == 1 || y == 8 || y == 9);
                    if (variant == 1 && (x == 10 || x == 11)) ink = true;
                    if (variant == 2 && (y == 16 || y == 17)) ink = true;
                    if (variant == 3 && x == y / 2) ink = true;
                    if (ink && gx + x < W && gy + y < H) {
                        bits[static_cast<size_t>(gy + y) * W + (gx + x)] = 1u;
                    }
                }
            }
        };
        for (int row = 0; row < 5; ++row) {
            for (int col = 0; col < 15; ++col) {
                draw_glyph(14 + col * 20, 14 + row * 34, (row + col) % 4);
            }
        }
        const std::string src_pbm = root + "/jb2_src.pbm";
        assert(write_pbm(src_pbm, W, H, bits));

        for (const auto& [name, flags, out_djvu] : std::vector<std::tuple<std::string, std::string, std::string>>{
                 {"JB2 Lossless", "-lossless", jb2_lossless},
                 {"JB2 Lossy",    "-lossy",    jb2_lossy}}) {
            const std::string ref_ppm = out_djvu + ".ref.ppm";
            assert(run_shell("cjb2 " + flags + " '" + src_pbm + "' '" + out_djvu + "'"));
            assert(run_shell("ddjvu -format=ppm '" + out_djvu + "' '" + ref_ppm + "'"));
            int rw = 0, rh = 0;
            std::vector<uint8_t> ref_rgb;
            assert(load_ppm_raw(ref_ppm, rw, rh, ref_rgb));
            auto dec = decode_image(out_djvu);
            assert(dec && dec.width == W && dec.height == H);
            const auto diff = compare_rgb(dec.rgb, ref_rgb);
            std::cout << "[" << name << "] max_diff=" << diff.max_diff
                      << " diff_px=" << diff.diff_pixels << "\n";
            assert(diff.max_diff == 0 && diff.diff_pixels == 0);
        }
    }

    // --- Test E: Compound Color Document (cpaldjvu: Sjbz + FGbz BZZ palette + BG44) ---
    const std::string compound_djvu = root + "/compound_fgbz.djvu";
    {
        const int W = 240, H = 180;
        std::vector<uint8_t> px(static_cast<size_t>(W) * H * 3u);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const size_t i = (static_cast<size_t>(y) * W + x) * 3u;
                // Soft cream background
                px[i + 0] = 245; px[i + 1] = 240; px[i + 2] = 225;
            }
        }
        auto fill_rect = [&](int x0, int y0, int rw, int rh, uint8_t r, uint8_t g, uint8_t b) {
            for (int y = y0; y < y0 + rh && y < H; ++y) {
                for (int x = x0; x < x0 + rw && x < W; ++x) {
                    const size_t i = (static_cast<size_t>(y) * W + x) * 3u;
                    px[i + 0] = r; px[i + 1] = g; px[i + 2] = b;
                }
            }
        };
        // Several distinct colored bars / glyphs on the cream background
        fill_rect(20, 20, 80, 24, 200, 30, 30);
        fill_rect(120, 20, 80, 24, 30, 140, 40);
        fill_rect(20, 70, 80, 24, 30, 50, 200);
        fill_rect(120, 70, 80, 24, 20, 20, 20);
        fill_rect(40, 120, 160, 30, 180, 90, 20);

        const std::string src_ppm = root + "/comp_src.ppm";
        const std::string ref_ppm = root + "/comp_ref.ppm";
        assert(write_ppm(src_ppm, W, H, px));
        assert(run_shell("cpaldjvu -colors 8 '" + src_ppm + "' '" + compound_djvu + "'"));
        assert(run_shell("ddjvu -format=ppm '" + compound_djvu + "' '" + ref_ppm + "'"));

        int rw = 0, rh = 0;
        std::vector<uint8_t> ref_rgb;
        assert(load_ppm_raw(ref_ppm, rw, rh, ref_rgb));
        auto dec = decode_image(compound_djvu);
        assert(dec && dec.width == W && dec.height == H);
        const auto diff = compare_rgb(dec.rgb, ref_rgb);
        std::cout << "[Compound FGbz+BG44] max_diff=" << diff.max_diff
                  << " mae=" << diff.mae << " diff_px=" << diff.diff_pixels << "\n";
        assert(diff.mae < 1.5);
    }

    // --- Test F: Multi-page Bundled DJVM (djvm -c) + Provider + ScanCoordinator ---
    const std::string book_dir = root + "/book_scan";
    fs::create_directories(book_dir);
    const std::string book_djvu = book_dir + "/multi_book.djvu";
    {
        assert(run_shell("djvm -c '" + book_djvu + "' '" + color_djvu + "' '" +
                         gray_djvu + "' '" + jb2_lossless + "' '" + compound_djvu + "'"));

        std::vector<DjvuPageDescriptor> pages;
        assert(default_djvu_image_provider().list_pages(book_djvu, pages));
        assert(pages.size() == 4);
        assert(pages[0].width == 256 && pages[0].height == 192);
        assert(pages[1].width == 200 && pages[1].height == 150);
        assert(pages[2].width == 320 && pages[2].height == 200);
        assert(pages[3].width == 240 && pages[3].height == 180);

        std::string h1, h2;
        for (int p = 1; p <= 4; ++p) {
            const std::string vpath = make_virtual_djvu_path(book_djvu, p);
            const auto pr = probe_image(vpath);
            assert(pr && pr.format == ImageFormat::DJVU);
            assert(pr.width == pages[static_cast<size_t>(p - 1)].width);
            assert(pr.height == pages[static_cast<size_t>(p - 1)].height);

            std::string h;
            assert(compute_file_hash(vpath, h) && h.size() == 32);
            if (p == 1) h1 = h;
            if (p == 2) h2 = h;

            auto full = decode_image(vpath);
            assert(full && full.width == pr.width && full.height == pr.height);

            const std::string ref_p = root + "/book_p" + std::to_string(p) + ".ppm";
            assert(run_shell("ddjvu -format=ppm -page=" + std::to_string(p) +
                             " '" + book_djvu + "' '" + ref_p + "'"));
            int rw = 0, rh = 0;
            std::vector<uint8_t> ref_rgb;
            assert(load_ppm_raw(ref_p, rw, rh, ref_rgb));
            assert(rw == full.width && rh == full.height);
            const auto diff = compare_rgb(full.rgb, ref_rgb);
            assert(diff.mae < 1.5);

            auto thumb = decode_image(vpath, 64, 64);
            assert(thumb && thumb.width <= 64 && thumb.height <= 64);
        }
        assert(h1 != h2);

        // Verify ScanCoordinator discovers all 4 pages cleanly
        moodycamel::ConcurrentQueue<UpdateEvent> q;
        ScanCoordinator sc(book_dir, q);
        sc.start();
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        int discovered = 0;
        bool scan_done = false;
        while (std::chrono::steady_clock::now() < deadline && !scan_done) {
            UpdateEvent ev;
            if (q.try_dequeue(ev)) {
                if (ev.type == UpdateEvent::Type::IMAGE_DISCOVERED) {
                    ++discovered;
                    assert(ev.image.width > 0 && ev.image.height > 0);
                } else if (ev.type == UpdateEvent::Type::SCAN_COMPLETE) {
                    scan_done = true;
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        sc.stop();
        assert(scan_done && discovered == 4);
    }

    // --- Test G: INFO Rotation (Cw90 = 5, Rot180 = 2, Ccw90 = 6) vs ddjvu ---
    {
        std::ifstream in(jb2_lossless, std::ios::binary);
        std::vector<uint8_t> orig((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // Locate INFO chunk payload (10 bytes; byte 9 is flags)
        size_t info_off = 0;
        for (size_t i = 0; i + 18 <= orig.size(); ++i) {
            if (orig[i] == 'I' && orig[i+1] == 'N' && orig[i+2] == 'F' && orig[i+3] == 'O') {
                info_off = i + 8;
                break;
            }
        }
        assert(info_off > 0);
        for (uint8_t rot_flag : {uint8_t(5), uint8_t(2), uint8_t(6)}) {
            auto patched = orig;
            patched[info_off + 9] = rot_flag;
            const std::string rpath = root + "/rot_" + std::to_string(rot_flag) + ".djvu";
            const std::string ref_ppm = rpath + ".ref.ppm";
            {
                std::ofstream out(rpath, std::ios::binary);
                out.write(reinterpret_cast<const char*>(patched.data()), static_cast<std::streamsize>(patched.size()));
            }
            assert(run_shell("ddjvu -format=ppm '" + rpath + "' '" + ref_ppm + "'"));
            int rw = 0, rh = 0;
            std::vector<uint8_t> ref_rgb;
            assert(load_ppm_raw(ref_ppm, rw, rh, ref_rgb));

            const auto pr = probe_image(rpath);
            assert(pr && pr.width == rw && pr.height == rh);
            auto dec = decode_image(rpath);
            assert(dec && dec.width == rw && dec.height == rh);
            const auto diff = compare_rgb(dec.rgb, ref_rgb);
            std::cout << "[Rotation flag=" << int(rot_flag) << "] " << dec.width << "x" << dec.height
                      << " max_diff=" << diff.max_diff << " diff_px=" << diff.diff_pixels << "\n";
            assert(diff.max_diff == 0 && diff.diff_pixels == 0);
        }
    }

    // --- Test H: LMDB DjVu Container Cache + Indirect DJVM Sibling Deduplication ---
    {
        DatabaseManager db;
        const std::string db_path = root + "/djvu_cache.db";
        assert(db.open(db_path));

        FileStamp bst;
        assert(read_file_stamp(book_djvu, bst));
        std::vector<DjvuPageDescriptor> bpages;
        std::vector<std::string> bsibs;
        assert(default_djvu_image_provider().list_pages(book_djvu, bpages, nullptr, &bsibs));
        assert(bpages.size() == 4 && bsibs.empty());
        assert(db.store_djvu_container(book_djvu, bst, bpages, {"/tmp/fake_sib.djvu"}));
        assert(db.store_djvu_container(root + "/deleted_book.djvu", bst, bpages, {}));

        CachedDjvuContainer loaded;
        assert(db.get_djvu_container(book_djvu, loaded));
        assert(loaded.stamp == bst && loaded.pages.size() == 4);
        assert(loaded.indirect_siblings.size() == 1 && loaded.indirect_siblings[0] == "/tmp/fake_sib.djvu");

        // garbage_collect must keep valid djvu: entries and drop missing djvu: entries
        db.garbage_collect("");
        CachedDjvuContainer after_prune;
        assert(db.get_djvu_container(book_djvu, after_prune) && after_prune.pages.size() == 4);
        assert(!db.get_djvu_container(root + "/deleted_book.djvu", after_prune));
        db.close();

        if (cmd_exists("djvmcvt")) {
            const std::string ind_dir = root + "/indirect_book";
            fs::create_directories(ind_dir);
            const std::string ind_idx = ind_dir + "/index.djvu";
            assert(run_shell("djvmcvt -i '" + book_djvu + "' '" + ind_dir + "' index.djvu"));

            std::vector<DjvuPageDescriptor> ipages;
            std::vector<std::string> isibs;
            assert(default_djvu_image_provider().list_pages(ind_idx, ipages, nullptr, &isibs));
            assert(ipages.size() == 4 && isibs.size() == 4);

            // ScanCoordinator must discover ONLY the 4 pages of index.djvu, NOT double-discover the 4 sibling .djvu files!
            moodycamel::ConcurrentQueue<UpdateEvent> iq;
            ScanCoordinator isc(ind_dir, iq, root + "/ind_scan.db");
            isc.start();
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            int idiscovered = 0;
            bool idone = false;
            while (std::chrono::steady_clock::now() < deadline && !idone) {
                UpdateEvent ev;
                if (iq.try_dequeue(ev)) {
                    if (ev.type == UpdateEvent::Type::IMAGE_DISCOVERED) {
                        ++idiscovered;
                        const auto vp = parse_virtual_image_path(ev.image.filepath);
                        assert(vp.is_virtual && vp.kind == ContainerKind::Djvu &&
                               vp.container_path == normalize_path(ind_idx));
                    } else if (ev.type == UpdateEvent::Type::SCAN_COMPLETE) {
                        idone = true;
                    }
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            isc.stop();
            assert(idone && idiscovered == 4);
            std::cout << "[Indirect DJVM Dedup + LMDB Cache] 4/4 unique pages verified\n";
        }
    }

    // --- Test I: Multi-band IW44 + Compound DjVu stream_page_rows bit-exact vs render_page ---
    {
        // Build a 600x700 color photo (spans 3 x 256-row bands!) to exercise IW44 band boundaries & halo
        const int BW = 600, BH = 700;
        const std::string big_ppm = root + "/big_color.ppm";
        const std::string big_djvu = root + "/big_color.djvu";
        std::vector<uint8_t> big_rgb(size_t(BW) * BH * 3);
        for (int y = 0; y < BH; ++y) {
            for (int x = 0; x < BW; ++x) {
                const size_t i = (size_t(y) * BW + x) * 3;
                big_rgb[i + 0] = static_cast<uint8_t>((x * 255) / (BW - 1));
                big_rgb[i + 1] = static_cast<uint8_t>((y * 255) / (BH - 1));
                big_rgb[i + 2] = static_cast<uint8_t>(((x + y) * 127) / (BW + BH));
            }
        }
        assert(write_ppm(big_ppm, BW, BH, big_rgb));
        assert(run_shell("c44 -slice 74+13+10 '" + big_ppm + "' '" + big_djvu + "'"));

        auto check_stream_matches_render = [](const std::string& path, int page_1based, const char* label) {
            std::vector<uint8_t> full_rgb;
            int fw = 0, fh = 0;
            assert(default_djvu_image_provider().decode_page(path, page_1based, 0, 0, full_rgb, fw, fh));
            assert(fw > 0 && fh > 0);

            std::vector<uint8_t> streamed_rgb(size_t(fw) * fh * 3, 0);
            int sw = 0, sh = 0;
            int rows = 0;
            assert(default_djvu_image_provider().stream_page_rows(
                path, page_1based, sw, sh,
                [&](int y, const uint8_t* row) -> bool {
                    assert(y == rows);
                    assert(sw == fw && sh == fh);
                    std::copy_n(row, size_t(fw) * 3, streamed_rgb.data() + size_t(y) * fw * 3);
                    ++rows;
                    return true;
                }));
            assert(rows == fh);
            const auto diff = compare_rgb(streamed_rgb, full_rgb);
            std::cout << "[Stream vs Render: " << label << "] " << fw << "x" << fh
                      << " max_diff=" << diff.max_diff << " diff_px=" << diff.diff_pixels << "\n";
            assert(diff.max_diff == 0 && diff.diff_pixels == 0);
        };

        check_stream_matches_render(big_djvu, 1, "600x700 Color IW44 (3 bands)");
        check_stream_matches_render(book_djvu, 1, "Bundled Page 1 (IW44)");
        check_stream_matches_render(book_djvu, 3, "Bundled Page 3 (JB2 Bitonal)");
        check_stream_matches_render(book_djvu, 4, "Bundled Page 4 (Compound FGbz+BG44)");

        // --- Test J: TileManager pyramid streaming on DjVu virtual page ---
        const std::string vbig = make_virtual_djvu_path(big_djvu, 1);
        const auto pr = probe_image(vbig);
        assert(pr && pr.format == ImageFormat::DJVU && pr.supports_tiles && pr.width == BW && pr.height == BH);

        std::string hash;
        assert(compute_file_hash(vbig, hash) && !hash.empty());

        moodycamel::ConcurrentQueue<UpdateEvent> tq;
        TileManager tm(tq, 1);
        tm.init(root + "/tile_cache");
        tm.request_tiles(1, vbig, hash, 1, 1);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        bool ready = false;
        while (std::chrono::steady_clock::now() < deadline && !ready) {
            UpdateEvent ev;
            if (tq.try_dequeue(ev)) {
                if (ev.type == UpdateEvent::Type::TILES_READY) ready = true;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        assert(ready && tm.are_tiles_ready(hash) && tm.max_zoom_level(hash) >= 1);
        // Trigger disk read of tile (0,0) at zoom 0 and wait for TILE_LOADED
        (void)tm.get_tile(hash, 0, 0, 0);
        std::shared_ptr<const TileManager::Tile> tile0;
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline && !tile0) {
            tile0 = tm.get_cached_tile_only(hash, 0, 0, 0);
            if (!tile0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(tile0 && tile0->width == TileManager::TILE_SIZE && tile0->height == TileManager::TILE_SIZE);
        std::cout << "[DjVu TileManager Pyramid] 600x700 z0..z" << tm.max_zoom_level(hash)
                  << " tile(0,0) verified (" << tile0->width << "x" << tile0->height << ")\n";
    }

    fs::remove_all(root);
    return 0;
}
