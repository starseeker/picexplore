#include "gui/main_window.h"
#include "utils.h"
#include "pdfimg.hpp"
#include <FL/Fl.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Image_Surface.H>
#include <FL/Fl_Menu_Button.H>
#include <FL/fl_draw.H>
#include "stb_image_write.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

struct MainWindowTestAccess {
    static void zoom_anchor_scroll(const std::string& base) {
        MainWindow window(800, 600, "Zoom anchor", base + "/a", base + "/cache.db");
        window.active_layout_ = LayoutEngine::LayoutType::JUSTIFIED;
        window.resize(0, 0, 800, 600);
        for (int i = 0; i < 200; ++i) {
            window.store_.add_image(base + "/a/img_" + std::to_string(i) + ".jpg", 1.5, 300, 200);
        }
        window.scan_complete_ = true;
        window.target_height_ = 150.0;
        window.recompute_layout(false);
        assert(window.layout_result_.total_height > 2000.0);

        const int initial_scroll = 1200;
        window.viewport_->set_scroll_offset(initial_scroll);
        window.scrollbar_->value(initial_scroll);

        const int cursor_vx = 250;
        const int cursor_vy = 200;
        window.capture_zoom_anchor(cursor_vx, cursor_vy, true);
        assert(window.zoom_anchor_.is_valid());
        const size_t anchor_id = window.zoom_anchor_.image_id();

        // Zoom in 3 notches without moving the cursor
        for (int step = 0; step < 3; ++step) {
            window.capture_zoom_anchor(cursor_vx, cursor_vy, true);
            assert(window.zoom_anchor_.image_id() == anchor_id);
            window.target_height_ = std::min(window.target_height_ * 1.2, 800.0);
            window.recompute_layout(false);

            bool found = false;
            for (const auto& box : window.layout_result_.boxes) {
                if (box.image_index == anchor_id) {
                    found = true;
                    double screen_y = (box.y + window.zoom_anchor_.box_frac_y() * box.h) - window.viewport_->scroll_offset();
                    assert(std::abs(screen_y - cursor_vy) <= 1.5);
                    break;
                }
            }
            assert(found);
        }

        // Zoom back out 3 notches without moving the cursor -> should return to initial_scroll
        for (int step = 0; step < 3; ++step) {
            window.capture_zoom_anchor(cursor_vx, cursor_vy, true);
            assert(window.zoom_anchor_.image_id() == anchor_id);
            window.target_height_ = std::max(window.target_height_ / 1.2, 50.0);
            window.recompute_layout(false);
        }
        assert(std::abs(window.viewport_->scroll_offset() - initial_scroll) <= 1);
    }

    static void dense_treemap(const std::string& base) {
        MainWindow window(640, 480, "Dense treemap", base + "/a", base + "/cache.db");
        window.active_layout_ = LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP;
        window.viewport_->resize(0, 0, 40, 40);
        for (int i = 0; i < 100; ++i) {
            window.store_.add_image(base + "/a/folder" + std::to_string(i) + "/photo.jpg", 1, 32, 32);
        }
        window.scan_complete_ = true;
        window.recompute_layout(false);
        assert(window.layout_result_.boxes.empty());
        assert(window.layout_result_.container_boxes.size() == 100);
        Fl_Image_Surface surface(40, 40);
        surface.set_current();
        surface.draw(window.viewport_);
        const auto& folder = window.layout_result_.container_boxes.front();
        auto* pixel = fl_read_image(nullptr,
            static_cast<int>(folder.x + folder.w / 2),
            static_cast<int>(folder.y + folder.h / 2), 1, 1);
        Fl_Display_Device::display_device()->set_current();
        assert(pixel);
        // Collapsed folders must still render instead of an empty-state message.
        assert(pixel[0] == 32 && pixel[1] == 34 && pixel[2] == 38);
        delete[] pixel;
    }

    static void tile_seams(const std::string& base) {
        MainWindow window(640, 480, "Tile seams", base + "/a", base + "/cache.db");
        window.viewport_->resize(0, 0, 600, 200);
        const std::string img_path = base + "/a/tiled.png";
        std::vector<uint8_t> white_rgb(1024 * 512 * 3, 240);
        assert(stbi_write_png(img_path.c_str(), 1024, 512, 3, white_rgb.data(), 1024 * 3));
        std::string hash;
        assert(compute_file_hash(img_path, hash));

        const auto id = window.store_.add_image(img_path, 2.0, 1024, 512);
        window.store_.get(id).content_hash = hash;
        TileManager tile_mgr(window.update_queue_);
        tile_mgr.init(base);
        tile_mgr.request_tiles(id, img_path, hash);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!tile_mgr.are_tiles_ready(hash)) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        while (!tile_mgr.get_tile(hash, 0, 0, 0) ||
               !tile_mgr.get_tile(hash, 1, 0, 0)) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        window.viewport_->enter_single_image(id);
        window.viewport_->set_tile_manager(&tile_mgr, hash, 1024, 512);
        window.viewport_->mark_full_res_ready();
        window.viewport_->zoom_ = 1.003f;
        window.viewport_->pan_x_ = 0.6f;
        window.viewport_->pan_y_ = 0.0f;
        window.viewport_->show_minimap_ = false;

        Fl_Image_Surface surface(600, 200);
        surface.set_current();
        surface.draw(window.viewport_);
        auto* row = fl_read_image(nullptr, 510, 50, 10, 1);
        Fl_Display_Device::display_device()->set_current();
        assert(row);
        for (int x = 0; x < 10; ++x) {
            assert(row[x * 3 + 0] > 200 && row[x * 3 + 1] > 200 && row[x * 3 + 2] > 200);
        }
        delete[] row;
    }

    static void info_panel_and_scheduler_hardening(const std::string& base) {
        // 1. InfoPanel malformed PNG EXIF safety (uint32 overflow 0xFFFFFFFC & >8MB chunk)
        {
            const std::string bad_png = base + "/malformed_exif.png";
            std::ofstream out(bad_png, std::ios::binary);
            const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
            const uint8_t overflow_len[4] = {0xFF, 0xFF, 0xFF, 0xFC};
            out.write(reinterpret_cast<const char*>(sig), 8);
            out.write(reinterpret_cast<const char*>(overflow_len), 4);
            out.write("eXIf", 4);
            out.close();
            assert(InfoPanel::extract_png_exif_from_file(bad_png).empty());

            const std::string huge_png = base + "/huge_exif.png";
            std::ofstream out2(huge_png, std::ios::binary);
            const uint8_t huge_len[4] = {0x02, 0x00, 0x00, 0x00}; // 32 MB > 8 MB cap
            out2.write(reinterpret_cast<const char*>(sig), 8);
            out2.write(reinterpret_cast<const char*>(huge_len), 4);
            out2.write("eXIf", 4);
            out2.close();
            assert(InfoPanel::extract_png_exif_from_file(huge_png).empty());
        }

        // 2. Exposure time formatting (>= 1s and < 1s) & UTF-8 codepoint boundary truncation
        assert(InfoPanel::format_exposure_time(2.5) == "2.5s");
        assert(InfoPanel::format_exposure_time(2.0) == "2s");
        assert(InfoPanel::format_exposure_time(1.0 / 125.0) == "1/125s");
        const std::string utf8 = "ab\xC3\xA9"; // "abé" (2-byte UTF-8)
        assert(InfoPanel::pop_utf8_codepoint(utf8) == "ab");
        const std::string emoji = "x\xF0\x9F\x93\x81"; // "x📁" (4-byte UTF-8)
        assert(InfoPanel::pop_utf8_codepoint(emoji) == "x");

        // 3. ThumbnailScheduler >512 visible treemap tiles must NOT livelock generation on refill
        {
            MainWindow window(800, 600, "Scheduler test", base + "/a", base + "/cache.db");
            window.active_layout_ = LayoutEngine::LayoutType::TREEMAP;
            window.viewport_->resize(0, 0, 800, 600);
            window.start();
            for (int i = 0; i < 650; ++i) {
                window.store_.add_image(base + "/a/t_" + std::to_string(i) + ".jpg", 1.0, 200, 200, 10000);
            }
            window.recompute_layout(true);
            const uint64_t gen_after_first = window.scheduler_.generation();
            assert(gen_after_first > 0);
            // Calling reprioritize again with identical view state must refill without bumping generation.
            window.reprioritize_thumbnails();
            assert(window.scheduler_.generation() == gen_after_first);
            window.hide();
        }
    }

    static void high_zoom_clipped_tiles_and_pan_clamp(const std::string& base) {
        MainWindow window(640, 480, "High zoom", base + "/a", base + "/cache.db");
        window.viewport_->resize(0, 0, 400, 300);
        const std::string img_path = base + "/a/big_zoom.png";
        std::vector<uint8_t> rgb(1024 * 512 * 3, 180);
        assert(stbi_write_png(img_path.c_str(), 1024, 512, 3, rgb.data(), 1024 * 3));
        std::string hash;
        assert(compute_file_hash(img_path, hash));

        const auto id = window.store_.add_image(img_path, 2.0, 1024, 512);
        window.store_.get(id).content_hash = hash;
        TileManager tile_mgr(window.update_queue_);
        tile_mgr.init(base);
        tile_mgr.request_tiles(id, img_path, hash);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!tile_mgr.are_tiles_ready(hash)) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        while (!tile_mgr.get_tile(hash, 0, 0, 0) || !tile_mgr.get_tile(hash, 0, 0, 1)) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        window.viewport_->enter_single_image(id);
        window.viewport_->set_tile_manager(&tile_mgr, hash, 1024, 512);
        window.viewport_->mark_full_res_ready();
        window.viewport_->show_minimap_ = false;

        // 16x zoom: unclipped 512x512 tile would allocate 8192x8192x3 = 201 MB.
        // Clipped rendering must keep draw_tmp_buf_ bounded to the 400x300 viewport (<= 360 KB).
        window.viewport_->zoom_ = 16.0f;
        window.viewport_->pan_x_ = 0.0f;
        window.viewport_->pan_y_ = 0.0f;
        Fl_Image_Surface surface(400, 300);
        surface.set_current();
        surface.draw(window.viewport_);
        Fl_Display_Device::display_device()->set_current();
        assert(window.viewport_->draw_tmp_buf_.size() <= 400u * 300u * 3u);

        // Coarse pyramid LOD rendering at 0.5x zoom (selects level 1)
        window.viewport_->zoom_ = 0.5f;
        window.viewport_->clamp_pan();
        surface.set_current();
        surface.draw(window.viewport_);
        auto* px = fl_read_image(nullptr, 200, 150, 1, 1);
        Fl_Display_Device::display_device()->set_current();
        assert(px && px[0] > 150 && px[1] > 150 && px[2] > 150);
        delete[] px;

        // Bounded pan clamping
        window.viewport_->zoom_ = 1.0f;
        window.viewport_->pan_x_ = 5000.0f;
        window.viewport_->pan_y_ = -5000.0f;
        window.viewport_->clamp_pan();
        assert(window.viewport_->pan_x_ == 0.0f);
        assert(window.viewport_->pan_y_ == 300.0f - 512.0f);
    }

    static void external_editor(const std::string& base) {
        auto args1 = split_command_args("gimp -n", "/tmp/my photo.jpg");
        assert(args1.size() == 3 && args1[0] == "gimp" && args1[1] == "-n" && args1[2] == "/tmp/my photo.jpg");

        auto args2 = split_command_args("my-editor --file \"%f\" --extra", "/tmp/a b.png");
        assert(args2.size() == 4 && args2[0] == "my-editor" && args2[1] == "--file" &&
               args2[2] == "/tmp/a b.png" && args2[3] == "--extra");

        auto editors = detect_external_editors("custom-img-edit");
        assert(!editors.empty() && editors.front().command == "custom-img-edit");

        std::string err;
        assert(!launch_external_editor("nonexistent_editor_binary_xyz123", "/tmp/test.jpg", &err));
        assert(!err.empty());

        const std::string marker = base + "/editor_out.txt";
        const std::string script = base + "/mock_editor.sh";
        {
            std::ofstream out(script);
            out << "#!/bin/sh\nprintf '%s' \"$1\" > \"" << marker << "\"\n";
        }
        chmod(script.c_str(), 0755);
        assert(find_executable_in_path(script));

        MainWindow window(640, 480, "External editor", base + "/a", base + "/cache.db");
        const std::string target_img = base + "/a/space name.jpg";
        window.open_in_external_editor(script, target_img);
        assert(std::string(window.statusbar_->label()).find("Opened in external editor") != std::string::npos);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!std::filesystem::exists(marker) || std::filesystem::file_size(marker) == 0) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::ifstream in(marker);
        std::string recorded((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        assert(recorded == target_img);
    }

    static void scan_scope_modes(const std::string& base) {
        const std::string dir = base + "/scope";
        std::filesystem::create_directories(dir + "/nested");
        auto write_img = [](const std::string& p) {
            auto jpeg = encode_jpeg(std::vector<uint8_t>(32 * 32 * 3, 128).data(), 32, 32);
            std::ofstream f(p, std::ios::binary);
            f.write(reinterpret_cast<const char*>(jpeg.data()), jpeg.size());
        };
        write_img(dir + "/top1.jpg");
        write_img(dir + "/top2.jpg");
        write_img(dir + "/nested/deep.jpg");

        // Non-recursive GUI mode
        {
            MainWindow win(640, 480, "Non-recursive", dir, base + "/scope.db");
            win.set_scan_scope(false);
            win.show();
            win.start();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!win.scan_complete_) {
                assert(std::chrono::steady_clock::now() < deadline);
                win.poll_events();
                Fl::check();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            assert(win.store_.size() == 2);
            win.hide();
        }

        // Explicit file list GUI mode
        {
            auto sel = resolve_input_targets({dir + "/top1.jpg", dir + "/nested/*.jpg"}, false);
            assert(sel.error.empty() && sel.files.size() == 2);
            MainWindow win(640, 480, "Explicit files", sel.root_directory, base + "/scope.db");
            win.set_scan_scope(sel.recursive, sel.files);
            win.show();
            win.start();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!win.scan_complete_) {
                assert(std::chrono::steady_clock::now() < deadline);
                win.poll_events();
                Fl::check();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            assert(win.store_.size() == 2);
            assert(win.store_.find_by_filepath(normalize_path(dir + "/top1.jpg")) != static_cast<size_t>(-1));
            assert(win.store_.find_by_filepath(normalize_path(dir + "/nested/deep.jpg")) != static_cast<size_t>(-1));
            win.hide();
        }

        // Single image argument opens directly in SINGLE_IMAGE viewer mode
        {
            auto sel = resolve_input_targets({dir + "/top1.jpg"}, false);
            assert(sel.error.empty() && sel.files.size() == 1);
            MainWindow win(640, 480, "Single image", sel.root_directory, base + "/scope.db");
            win.set_scan_scope(sel.recursive, sel.files);
            win.show();
            win.start();
            assert(win.viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE);
            assert(win.viewport_->get_current_single_image_path() == normalize_path(dir + "/top1.jpg"));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!win.viewport_->full_res_ready_ || !win.scan_complete_) {
                assert(std::chrono::steady_clock::now() < deadline);
                win.poll_events();
                Fl::check();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            assert(win.viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE);
            win.hide();
        }

        // View config persistence vs session-only toggles
        {
            AppSettings initial;
            initial.save();

            MainWindow win(640, 480, "Settings test", dir, base + "/scope.db");
            win.settings_.save_window_size = true;
            win.set_hierarchy_thumbnail_threshold(24.0);
            win.deduplicate_flat_views_ = false;
            win.sift_thumbnail_size_ = 256;
            win.toggle_info_panel();
            win.info_panel_width_ = 330;
            win.info_panel_->set_font_size(18);
            win.viewport_->set_show_minimap(false);
            win.hide(); // Saves window size, but must NOT persist unsaved view config toggles

            AppSettings after_hide;
            after_hide.load();
            assert(after_hide.hierarchy_thumbnail_threshold == 1.0);
            assert(after_hide.deduplicate_flat_views == true);
            assert(after_hide.sift_thumbnail_size == 512);
            assert(after_hide.info_panel_visible == false);
            assert(after_hide.show_minimap == true);

            win.save_view_config();
            MainWindow restored(640, 480, "Restored settings", dir, base + "/scope.db");
            assert(restored.hierarchy_thumbnail_threshold_ == 24.0);
            assert(restored.deduplicate_flat_views_ == false);
            assert(restored.sift_thumbnail_size_ == 256);
            assert(restored.info_panel_visible_ == true);
            assert(restored.info_panel_width_ == 330);
            assert(restored.info_panel_->get_font_size() == 18);
            assert(restored.viewport_->show_minimap() == false);
        }
    }

    static void pdf_container_browsing(const std::string& base) {
        const std::string dir = base + "/pdf_gui";
        std::filesystem::create_directories(dir);
        // Write 1 standalone JPEG
        auto standalone_jpg = encode_jpeg(std::vector<uint8_t>(96 * 96 * 3, 140).data(), 96, 96);
        {
            std::ofstream f(dir + "/photo.jpg", std::ios::binary);
            f.write(reinterpret_cast<const char*>(standalone_jpg.data()), standalone_jpg.size());
        }
        // Write a 2-page PDF containing 2 embedded images
        const std::string pdf_path = normalize_path(dir + "/report.pdf");
        {
            pdfimg::PDFDocument doc;
            assert(doc.open_stream(pdf_path));
            std::vector<uint8_t> p1(128 * 96 * 3, 200);
            std::vector<uint8_t> p2(96 * 128 * 3, 80);
            doc.add_image_page(p1.data(), 128, 96, 128 * 3, true, pdfimg::CompressionType::JPEG, 150.0, 90);
            doc.add_image_page(p2.data(), 96, 128, 96 * 3, true, pdfimg::CompressionType::Flate, 150.0);
            assert(doc.save(pdf_path));
        }

        // 1. Directory scan includes PDF container box + embedded images, supports drilling in and toggling off/on
        {
            AppSettings defaults;
            defaults.save();

            MainWindow win(800, 600, "PDF GUI", dir, base + "/pdf_gui.db");
            win.active_layout_ = LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP;
            win.show();
            win.start();
            auto until = [&](auto cond) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                do {
                    win.poll_events();
                    Fl::check();
                    if (cond()) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                } while (std::chrono::steady_clock::now() < deadline);
                assert(false && "PDF GUI test timed out");
            };
            until([&] { return win.scan_complete_ && win.store_.size() == 3 && !win.layout_dirty_; });

            bool found_pdf_container = false;
            std::string first_virtual_path;
            for (const auto& cbox : win.layout_result_.container_boxes) {
                if (cbox.dir_path == pdf_path) found_pdf_container = true;
            }
            assert(found_pdf_container);
            for (size_t i = 0; i < win.store_.size(); ++i) {
                const auto& p = win.store_.at_position(i).filepath;
                if (parse_virtual_image_path(p).is_virtual) {
                    first_virtual_path = p;
                    break;
                }
            }
            assert(!first_virtual_path.empty());

            // InfoPanel embedded PDF metadata summary
            const std::string pdf_meta = InfoPanel::format_exif_summary(first_virtual_path);
            assert(pdf_meta.find("Embedded PDF Image") != std::string::npos);
            assert(pdf_meta.find(pdf_path) != std::string::npos);

            // Drill into PDF container via directory filter
            win.apply_directory_filter(pdf_path);
            assert(win.directory_filter_ == pdf_path);
            assert(win.layout_result_.boxes.size() == 2);

            // Toggle PDFs off -> PDF images disappear and PDF filter clears
            win.set_include_pdfs(false);
            until([&] { return win.scan_complete_ && win.store_.size() == 1 && !win.layout_dirty_; });
            assert(win.directory_filter_.empty());

            // Toggle PDFs back on -> PDF images reappear from cache
            win.set_include_pdfs(true);
            until([&] { return win.scan_complete_ && win.store_.size() == 3 && !win.layout_dirty_; });
            win.hide();
        }

        // 2. Single PDF CLI target opens gallery/treemap of its images (NOT single-image mode on the .pdf)
        {
            auto sel = resolve_input_targets({pdf_path}, false, "", true);
            assert(sel.error.empty() && sel.files.size() == 1 && sel.files[0] == pdf_path);
            MainWindow win(640, 480, "Single PDF", sel.root_directory, base + "/pdf_gui.db");
            win.set_scan_scope(sel.recursive, sel.files);
            win.show();
            win.start();
            assert(win.viewport_->current_mode() == VirtualViewport::ViewMode::GRID);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!win.scan_complete_ || win.store_.size() != 2) {
                assert(std::chrono::steady_clock::now() < deadline);
                win.poll_events();
                Fl::check();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            assert(win.viewport_->current_mode() == VirtualViewport::ViewMode::GRID);
            win.hide();
        }
    }

    static void watch_status(const std::string& base) {
        MainWindow window(640, 480, "Watch status", base + "/a", base + "/cache.db");
        const auto id = window.store_.add_image(base + "/a/photo.jpg", 1, 32, 32);
        window.scan_complete_ = true;
        window.layout_dirty_ = false;
        window.update_statusbar();
        const std::string gallery_status = window.statusbar_->label();
        const std::string warning = "File watch limit reached. Periodic scans remain active.";
        auto send = [&](UpdateEvent::Type type, const std::string& message) {
            window.update_queue_.enqueue(UpdateEvent::make_message(type, message));
            window.poll_events();
        };
        auto expire = [&] {
            window.watch_status_until_ = std::chrono::steady_clock::now() - std::chrono::seconds(1);
            window.poll_events(); // Restore image information even without a new event.
        };
        send(UpdateEvent::Type::WATCH_STATUS, warning);
        assert(window.statusbar_->label() == warning);
        const auto deadline = window.watch_status_until_;
        send(UpdateEvent::Type::WATCH_STATUS, warning);
        assert(window.watch_status_until_ == deadline);
        expire();
        assert(window.statusbar_->label() == gallery_status);
        assert(window.statusbar_->tooltip() == warning);
        send(UpdateEvent::Type::WATCH_STATUS, warning);
        assert(window.statusbar_->label() == gallery_status);

        window.viewport_->enter_single_image(id);
        window.update_statusbar();
        const std::string image_status = window.statusbar_->label();
        assert(image_status.find("photo.jpg") != std::string::npos);
        send(UpdateEvent::Type::WATCH_STATUS, "Could not restart file watching");
        expire();
        assert(window.statusbar_->label() == image_status);

        send(UpdateEvent::Type::DATABASE_ERROR, "Cache unavailable");
        send(UpdateEvent::Type::WATCH_STATUS, warning);
        expire();
        assert(std::string(window.statusbar_->label()) == "Cache unavailable");
        window.viewport_->exit_single_image();
        window.switch_directory(base + "/b");
        assert(window.watch_status_.empty());
        assert(window.statusbar_->tooltip() == nullptr);
    }

    static void controls(const std::string& base) {
        const auto path = base + "/controls";
        std::filesystem::create_directories(path + "/album");
        for (int i = 0; i < 3; ++i) {
            auto rgb = std::vector<uint8_t>(180 * 120 * 3);
            for (int y = 0; y < 120; ++y) for (int x = 0; x < 180; ++x) {
                rgb[(y * 180 + x) * 3 + (i % 3)] = 80 + x / 2;
                rgb[(y * 180 + x) * 3 + ((i + 1) % 3)] = y + 60;
            }
            const auto jpeg = encode_jpeg(rgb.data(), 180, 120);
            std::ofstream file(path + "/album/" + std::to_string(i) + ".jpg", std::ios::binary);
            file.write(reinterpret_cast<const char*>(jpeg.data()), jpeg.size());
        }
        const auto relative_path = std::filesystem::relative(path).string() + "/./";
        MainWindow window(900, 620, "PicExplore navigation", relative_path, base + "/controls.db");
        window.show(); window.start();
        auto until = [&](auto condition) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            do {
                window.poll_events(); Fl::check();
                if (condition()) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            } while (std::chrono::steady_clock::now() < deadline);
            assert(false && "GUI control update timed out");
        };
        until([&] { return window.store_.size() == 3 && window.pending_db_build_.empty() && !window.layout_dirty_; });
        assert(window.layout_result_.layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP);
        assert(window.layout_result_.boxes.size() == 3);
        assert(window.layout_result_.container_boxes.size() == 1);
        assert(window.layout_result_.container_boxes.front().dir_path == path + "/album");
        assert(window.breadcrumbs_->visible() && window.layout_choice_->visible());
        window.layout_choice_->value(0); window.layout_choice_->do_callback();
        assert(window.layout_mode() == LayoutEngine::LayoutType::JUSTIFIED);
        window.apply_directory_filter(relative_path + "album");
        assert(window.layout_result_.boxes.size() == 3);
        assert(window.breadcrumb_paths_.size() == 2);
        assert(window.viewport_->gallery_key(FL_Home));
        const auto first = window.viewport_->get_selected_image();
        assert(window.store_.contains(first));
        assert(window.viewport_->gallery_key(FL_Right));
        assert(window.viewport_->get_selected_image() != first);
        Fl::check(); Fl::flush(); window.make_current();
        auto* screenshot = fl_read_image(nullptr, 0, 0, window.w(), window.h());
        if (screenshot) {
            stbi_write_png("/tmp/px-ui-gallery.png", window.w(), window.h(), 3, screenshot, window.w() * 3);
            delete[] screenshot;
        }
        assert(window.viewport_->gallery_key(FL_Enter));
        until([&] { return window.viewport_->full_res_ready_; });
        const auto viewed = window.viewport_->current_single_image();
        window.rescan_and_retry();
        until([&] { return window.viewport_->full_res_ready_ && window.scan_complete_; });
        assert(window.viewport_->current_single_image() == viewed);
        // Navigation can see the previous layout briefly after a deletion.
        const auto last = window.layout_result_.boxes.back().image_index;
        if (last != viewed) window.store_.remove_image(window.store_.get(last).filepath);
        window.navigate_single_image(1);
        assert(window.viewport_->current_single_image() == viewed);
        window.exit_single_image_mode();
        window.layout_choice_->value(2); window.layout_choice_->do_callback();
        assert(window.layout_mode() == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP);
        const auto deleted = window.store_.get(viewed).filepath;
        std::filesystem::remove(deleted);
        window.rescan_and_retry();
        until([&] { return !window.store_.contains(viewed); });
        assert(window.breadcrumbs_->visible());
        window.switch_directory(relative_path);
        until([&] { return window.store_.size() == 2 && !window.layout_dirty_; });
        assert(window.layout_result_.boxes.size() == 2);
        assert(window.layout_result_.container_boxes.size() == 1);
        window.hide();
    }
    static void run(const std::string& base) {
        MainWindow window(640, 480, "Session test", base + "/a", base + "/cache.db");
        window.show();
        window.start();
        const auto first_session = window.session_id_;
        window.start();
        assert(window.session_id_ == first_session);
        const auto id = window.store_.add_image(base + "/a/photo.jpg", 1, 32, 32);
        auto old = UpdateEvent::make_thumb_rgb_ready(id, base + "/a/photo.jpg", "old",
            ThumbQuality::SMALL, std::vector<uint8_t>(3, 99), 1, 1, 0);
        old.session = first_session;
        old.job = {first_session, id, 1, 0};

        window.switch_directory(base + "/b");
        assert(window.session_id_ != first_session);
        assert(window.db_path_ == base + "/cache.db");
        window.update_queue_.enqueue(old); // A late completion from the closed session.
        const auto fresh = window.store_.add_image(base + "/b/photo.jpg", 1, 32, 32);
        assert(fresh != id);
        window.poll_events();
        assert(window.store_.get(fresh).scaled.rgb_data.empty());

        auto stale_revision = UpdateEvent::make_thumb_rgb_ready(fresh, base + "/b/photo.jpg", "old",
            ThumbQuality::SMALL, std::vector<uint8_t>(3, 99), 1, 1, 0);
        stale_revision.session = window.session_id_;
        stale_revision.job = {window.session_id_, fresh, 1, 0};
        window.store_.get(fresh).revision = 2;
        window.update_queue_.enqueue(stale_revision);
        window.poll_events();
        assert(window.store_.get(fresh).scaled.rgb_data.empty());

        window.viewport_->enter_single_image(fresh);
        window.viewer_request_ = 7;
        auto old_view = UpdateEvent::make_full_res_ready(fresh, base + "/b/photo.jpg", {}, 0, 0);
        old_view.session = window.session_id_;
        old_view.job = {window.session_id_, fresh, 2, 6};
        window.statusbar_->copy_label("new request");
        window.update_queue_.enqueue(old_view);
        window.poll_events();
        assert(!window.viewport_->full_res_ready_);
        window.hide();
    }
};

int main() {
    Fl::lock();
    char pattern[] = "/tmp/px-session-XXXXXX";
    const char* tmp = mkdtemp(pattern);
    assert(tmp);
    const std::string base(tmp);
    std::filesystem::create_directories(base + "/a");
    std::filesystem::create_directories(base + "/b");
    setenv("PICEXPLORE_CACHE_DIR", (base + "/settings").c_str(), 1);
    MainWindowTestAccess::watch_status(base);
    MainWindowTestAccess::run(base);
    MainWindowTestAccess::controls(base);
    MainWindowTestAccess::dense_treemap(base);
    MainWindowTestAccess::zoom_anchor_scroll(base);
    MainWindowTestAccess::tile_seams(base);
    MainWindowTestAccess::high_zoom_clipped_tiles_and_pan_clamp(base);
    MainWindowTestAccess::info_panel_and_scheduler_hardening(base);
    MainWindowTestAccess::external_editor(base);
    MainWindowTestAccess::scan_scope_modes(base);
    MainWindowTestAccess::pdf_container_browsing(base);
    std::filesystem::remove_all(base);
}
