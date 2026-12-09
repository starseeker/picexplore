#include "main_window.h"
#include "pdf_export_dialog.h"
#include "../database.h"
#include "../pdf_image_provider.h"
#include "../djvu_image_reader.h"
#include "../archive_image_provider.h"
#include "stb_image_write.h"
#include <FL/Fl.H>
#include <FL/Fl_Menu_Button.H>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_File_Chooser.H>
#include <FL/fl_ask.H>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>
#include <unordered_set>

void MainWindow::open_directory_dialog() {
    const char* chosen = fl_dir_chooser("Select Directory to Explore", directory_.c_str(), 0);
    if (chosen && strlen(chosen) > 0) {
        namespace fs = std::filesystem;
        if (fs::exists(chosen) && fs::is_directory(chosen)) {
            switch_directory(chosen);
        }
    }
}

void MainWindow::switch_directory(const std::string& new_dir) {
    namespace fs = std::filesystem;
    if (new_dir.empty() || !fs::exists(new_dir) || !fs::is_directory(new_dir)) return;

    if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
        exit_single_image_mode();
    }

    stop_session();

    background_error_.clear();
    directory_ = normalize_path(new_dir);
    recursive_ = true;
    has_explicit_files_ = false;
    open_single_image_on_start_ = false;
    explicit_files_.clear();
    db_path_ = explicit_db_path_;
    directory_filter_.clear();
    pre_viewer_filter_.clear();
    current_selected_filepath_.clear();

    store_.clear();
    pending_db_build_.clear();
    scheduler_.reset();
    db_build_total_ = 0;
    scan_complete_ = false;
    zoom_anchor_.invalidate();
    layout_dirty_ = true;

    viewport_->set_selected_image((size_t)-1);
    viewport_->set_scroll_offset(0);
    scrollbar_->value(0);

    info_panel_->set_root_dir(directory_);
    if (info_panel_visible_) {
        info_panel_->clear_info();
    }

    start();
}

void MainWindow::open_in_external_editor(const std::string& command_str, const std::string& filepath) {
    if (filepath.empty()) return;
    std::string target_path = filepath;
    const auto vp = parse_virtual_image_path(filepath);
    if (vp.is_virtual) {
        namespace fs = std::filesystem;
        std::vector<uint8_t> bytes;
        std::string ext = vp.ext.empty() ? "png" : vp.ext;
        std::string default_leaf;
        if (vp.kind == ContainerKind::Pdf) {
            auto extracted = default_pdf_image_provider().extract_image(vp.container_path, vp.obj_num);
            if (!extracted) {
                std::string msg = "Could not extract embedded PDF image: " + extracted.error;
                fl_alert("%s", msg.c_str());
                return;
            }
            bytes = std::move(extracted.bytes);
            ext = extracted.ext;
            default_leaf = is_pdf_mosaic_id(vp.obj_num)
                ? ("p" + std::to_string(vp.page) + "_mosaic" + std::to_string(pdf_mosaic_group(vp.obj_num) + 1) + "." + ext)
                : ("p" + std::to_string(vp.page) + "_obj" + std::to_string(vp.obj_num) + "." + ext);
        } else if (vp.kind == ContainerKind::MultiTiff) {
            std::vector<uint8_t> rgb;
            int rw = 0, rh = 0;
            if (!load_tiff_file(vp.container_path, 0, 0, rgb, rw, rh, nullptr, nullptr, nullptr, vp.page) ||
                rw <= 0 || rh <= 0) {
                fl_alert("Could not decode TIFF page %d from %s", vp.page, vp.container_path.c_str());
                return;
            }
            auto png_cb = [](void* ctx, void* data, int size) {
                auto* out = static_cast<std::vector<uint8_t>*>(ctx);
                const auto* p = static_cast<const uint8_t*>(data);
                out->insert(out->end(), p, p + size);
            };
            stbi_write_png_to_func(png_cb, &bytes, rw, rh, 3, rgb.data(), rw * 3);
            ext = "png";
            default_leaf = "p" + std::to_string(vp.page) + ".png";
        } else if (vp.kind == ContainerKind::Djvu) {
            std::vector<uint8_t> rgb;
            int rw = 0, rh = 0;
            if (!default_djvu_image_provider().decode_page(vp.container_path, vp.page, 0, 0, rgb, rw, rh) ||
                rw <= 0 || rh <= 0) {
                fl_alert("Could not decode DjVu page %d from %s", vp.page, vp.container_path.c_str());
                return;
            }
            auto png_cb = [](void* ctx, void* data, int size) {
                auto* out = static_cast<std::vector<uint8_t>*>(ctx);
                const auto* p = static_cast<const uint8_t*>(data);
                out->insert(out->end(), p, p + size);
            };
            stbi_write_png_to_func(png_cb, &bytes, rw, rh, 3, rgb.data(), rw * 3);
            ext = "png";
            default_leaf = "p" + std::to_string(vp.page) + ".png";
        } else {
            if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes) || bytes.empty()) {
                fl_alert("Could not extract embedded image from %s", vp.container_path.c_str());
                return;
            }
            default_leaf = fs::path(vp.member_path).filename().string();
        }
        fs::path out_dir = fs::path(cache_dir_) / "extracted";
        std::error_code ec;
        fs::create_directories(out_dir, ec);
        std::string stem = fs::path(vp.container_path).stem().string();
        std::string safe_stem;
        for (char c : stem) {
            safe_stem.push_back((std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ? c : '_');
        }
        if (safe_stem.empty()) safe_stem = "container";
        fs::path out_file = out_dir / (safe_stem + "_" + default_leaf);
        std::ofstream out(out_file, std::ios::binary | std::ios::trunc);
        if (!out.is_open() || !out.write(reinterpret_cast<const char*>(bytes.data()),
                                         static_cast<std::streamsize>(bytes.size()))) {
            fl_alert("Could not write temporary extracted image to %s", out_file.string().c_str());
            return;
        }
        target_path = out_file.string();
    }
    std::string err;
    if (!launch_external_editor(command_str, target_path, &err)) {
        std::string msg = "Could not launch external editor \"" + command_str + "\": " + err;
        fl_alert("%s", msg.c_str());
        return;
    }
    std::string filename = std::filesystem::path(target_path).filename().string();
    std::string label = (vp.is_virtual ? "  Extracted & opened in external editor (" : "  Opened in external editor (")
                        + command_str + "): " + filename;
    statusbar_->copy_label(label.c_str());
    statusbar_->redraw();
}

void MainWindow::extract_pdf_image_dialog(const std::string& virtual_path) {
    const auto vp = parse_virtual_image_path(virtual_path);
    if (!vp.is_virtual) return;

    namespace fs = std::filesystem;
    std::vector<uint8_t> bytes;
    std::string ext = vp.ext.empty() ? "png" : vp.ext;
    fs::path default_path;
    if (vp.kind == ContainerKind::Pdf) {
        auto extracted = default_pdf_image_provider().extract_image(vp.container_path, vp.obj_num);
        if (!extracted) {
            std::string msg = "Could not extract embedded PDF image: " + extracted.error;
            fl_alert("%s", msg.c_str());
            return;
        }
        bytes = std::move(extracted.bytes);
        ext = extracted.ext;
        std::string stem = fs::path(vp.container_path).stem().string();
        const std::string tag = is_pdf_mosaic_id(vp.obj_num)
            ? ("_mosaic" + std::to_string(pdf_mosaic_group(vp.obj_num) + 1))
            : ("_obj" + std::to_string(vp.obj_num));
        default_path = fs::path(vp.container_path).parent_path() /
            (stem + "_p" + std::to_string(vp.page) + tag + "." + ext);
    } else if (vp.kind == ContainerKind::MultiTiff) {
        std::vector<uint8_t> rgb;
        int rw = 0, rh = 0;
        if (!load_tiff_file(vp.container_path, 0, 0, rgb, rw, rh, nullptr, nullptr, nullptr, vp.page) ||
            rw <= 0 || rh <= 0) {
            fl_alert("Could not decode TIFF page %d from %s", vp.page, vp.container_path.c_str());
            return;
        }
        auto png_cb = [](void* ctx, void* data, int size) {
            auto* out = static_cast<std::vector<uint8_t>*>(ctx);
            const auto* p = static_cast<const uint8_t*>(data);
            out->insert(out->end(), p, p + size);
        };
        stbi_write_png_to_func(png_cb, &bytes, rw, rh, 3, rgb.data(), rw * 3);
        ext = "png";
        std::string stem = fs::path(vp.container_path).stem().string();
        default_path = fs::path(vp.container_path).parent_path() /
            (stem + "_p" + std::to_string(vp.page) + ".png");
    } else if (vp.kind == ContainerKind::Djvu) {
        std::vector<uint8_t> rgb;
        int rw = 0, rh = 0;
        if (!default_djvu_image_provider().decode_page(vp.container_path, vp.page, 0, 0, rgb, rw, rh) ||
            rw <= 0 || rh <= 0) {
            fl_alert("Could not decode DjVu page %d from %s", vp.page, vp.container_path.c_str());
            return;
        }
        auto png_cb = [](void* ctx, void* data, int size) {
            auto* out = static_cast<std::vector<uint8_t>*>(ctx);
            const auto* p = static_cast<const uint8_t*>(data);
            out->insert(out->end(), p, p + size);
        };
        stbi_write_png_to_func(png_cb, &bytes, rw, rh, 3, rgb.data(), rw * 3);
        ext = "png";
        std::string stem = fs::path(vp.container_path).stem().string();
        default_path = fs::path(vp.container_path).parent_path() /
            (stem + "_p" + std::to_string(vp.page) + ".png");
    } else {
        if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes) || bytes.empty()) {
            fl_alert("Could not extract embedded image from %s", vp.container_path.c_str());
            return;
        }
        default_path = fs::path(vp.container_path).parent_path() / fs::path(vp.member_path).filename();
    }

    std::string pattern = "*." + ext;
    const char* chosen = fl_file_chooser("Extract Embedded Image As...", pattern.c_str(), default_path.string().c_str(), 0);
    if (!chosen || !chosen[0]) return;

    std::ofstream out(chosen, std::ios::binary | std::ios::trunc);
    if (!out.is_open() || !out.write(reinterpret_cast<const char*>(bytes.data()),
                                     static_cast<std::streamsize>(bytes.size()))) {
        fl_alert("Could not write extracted image to %s", chosen);
        return;
    }
    std::string label = "  Extracted image to: " + std::string(chosen);
    statusbar_->copy_label(label.c_str());
    statusbar_->redraw();
}

void MainWindow::open_source_pdf(const std::string& pdf_path) {
    if (pdf_path.empty()) return;
    std::string err;
    if (!open_with_system_default(pdf_path, &err)) {
        std::string msg = "Could not open source file \"" + pdf_path + "\": " + err;
        fl_alert("%s", msg.c_str());
        return;
    }
    std::string filename = std::filesystem::path(pdf_path).filename().string();
    std::string label = "  Opened source file: " + filename;
    statusbar_->copy_label(label.c_str());
    statusbar_->redraw();
}

void MainWindow::prompt_custom_external_editor(const std::string& filepath) {
    if (filepath.empty()) return;
    const char* val = fl_input(
        "Enter external image editor command (use %%f or {} for file path, or omit to append):",
        settings_.external_editor.c_str());
    if (!val) return;
    std::string cmd(val);
    size_t first = cmd.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return;
    size_t last = cmd.find_last_not_of(" \t\r\n");
    cmd = cmd.substr(first, last - first + 1);
    settings_.external_editor = cmd;
    settings_.save();
    open_in_external_editor(cmd, filepath);
}

void MainWindow::show_context_menu(int screen_x, int screen_y, const std::string& hit_image, const std::string& hit_dir) {
    namespace fs = std::filesystem;

    struct ContextItem {
        std::string text;
        int shortcut = 0;
        int flags = 0;
        std::function<void()> callback;
        bool is_submenu_end = false;
    };

    std::vector<ContextItem> items;

    auto append_external_editor_menu = [&](const std::string& image_path, bool divider_after) {
        if (image_path.empty()) return;
        items.push_back({"Open in External Editor", 0, FL_SUBMENU | (divider_after ? FL_MENU_DIVIDER : 0), nullptr, false});
        auto editors = detect_external_editors(settings_.external_editor);
        for (const auto& ed : editors) {
            std::string cmd = ed.command;
            items.push_back({ed.label, 0, 0, [this, cmd, image_path]() {
                open_in_external_editor(cmd, image_path);
            }, false});
        }
        if (!editors.empty()) {
            items.back().flags |= FL_MENU_DIVIDER;
        }
        items.push_back({"Custom Command...", 0, 0, [this, image_path]() {
            prompt_custom_external_editor(image_path);
        }, false});
        items.push_back({"", 0, 0, nullptr, true});
    };

    if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
        // Single Image Mode context menu
        std::string single_path = !hit_image.empty() ? hit_image : viewport_->get_current_single_image_path();
        if (!single_path.empty()) {
            const auto vp = parse_virtual_image_path(single_path);
            if (vp.is_virtual) {
                items.push_back({"Extract Image As...", 0, 0, [this, single_path]() {
                    extract_pdf_image_dialog(single_path);
                }});
                const char* open_src_lbl = (vp.kind == ContainerKind::Pdf) ? "Open Source PDF"
                    : (vp.kind == ContainerKind::Djvu) ? "Open Source DjVu"
                    : ((vp.kind == ContainerKind::OfficeZip || vp.kind == ContainerKind::LegacyDoc)
                        ? "Open Source Document" : "Open Source Archive");
                items.push_back({open_src_lbl, 0, 0, [this, cpath = vp.container_path]() {
                    open_source_pdf(cpath);
                }});
            }
            append_external_editor_menu(single_path, true);
        }

        items.push_back({"Reset Zoom (Fit to Window)", 0, 0, [this]() {
            viewport_->reset_zoom();
        }});
        items.push_back({"Zoom In", 0, 0, [this]() {
            viewport_->zoom_in_center();
        }});
        items.push_back({"Zoom Out", 0, 0, [this]() {
            viewport_->zoom_out_center();
        }});
        items.push_back({"Actual Size (100%)", 0, 0, [this]() {
            viewport_->zoom_actual_size();
        }});
        if (!items.empty()) items.back().flags |= FL_MENU_DIVIDER;

        items.push_back({"Previous Image", FL_Left, 0, [this]() {
            navigate_single_image(-1);
        }});
        items.push_back({"Next Image", FL_Right, 0, [this]() {
            navigate_single_image(1);
        }});
        if (!items.empty()) items.back().flags |= FL_MENU_DIVIDER;

        int info_flag = FL_MENU_TOGGLE | (info_panel_visible_ ? FL_MENU_VALUE : 0);
        items.push_back({"Information Panel", 0, info_flag, [this]() {
            toggle_info_panel();
        }});
        items.push_back({"Exit Image Viewer (Esc)", FL_Escape, 0, [this]() {
            exit_single_image_mode();
        }});
    } else {
        // Overview Modes (Grid, Flat Treemap, Hierarchical Treemap)
        if (!hit_image.empty()) {
            size_t idx = store_.find_by_filepath(hit_image);
            if (idx != (size_t)-1) {
                // Select image visually
                viewport_->set_selected_image(idx);
                current_selected_filepath_ = hit_image;
                if (info_panel_visible_) {
                    auto& entry = store_.get(idx);
                    if (entry.content_hash.empty() && db_ && db_->is_open()) {
                        std::string h;
                        if (db_->get_hash_for_path(hit_image, h)) store_.set_content_hash(idx, h);
                    }
                    info_panel_->display_info(entry, store_.get_filepaths_for_hash(entry.content_hash, hit_image));
                }

                items.push_back({"Open in Image Viewer", 0, 0, [this, idx, hit_image]() {
                    enter_single_image_mode(idx, hit_image);
                }});
                const auto hit_vp = parse_virtual_image_path(hit_image);
                if (hit_vp.is_virtual) {
                    items.push_back({"Extract Image As...", 0, 0, [this, hit_image]() {
                        extract_pdf_image_dialog(hit_image);
                    }});
                    const char* open_src_lbl = (hit_vp.kind == ContainerKind::Pdf) ? "Open Source PDF"
                        : (hit_vp.kind == ContainerKind::Djvu) ? "Open Source DjVu"
                        : ((hit_vp.kind == ContainerKind::OfficeZip || hit_vp.kind == ContainerKind::LegacyDoc)
                            ? "Open Source Document" : "Open Source Archive");
                    items.push_back({open_src_lbl, 0, 0, [this, cpath = hit_vp.container_path]() {
                        open_source_pdf(cpath);
                    }});
                }
                append_external_editor_menu(hit_image, false);
                if (!info_panel_visible_) {
                    items.push_back({"Show in Information Panel", 0, 0, [this]() {
                        toggle_info_panel();
                    }});
                }
                items.push_back({"Sort by SIFT Similarity (Fast)", 0, 0, [this, hit_image]() {
                    sort_by_sift_similarity(hit_image, false);
                }});
                items.push_back({"Sort by SIFT Similarity (High Accuracy)", 0, 0, [this, hit_image]() {
                    sort_by_sift_similarity(hit_image, true);
                }});
                if (!items.empty()) items.back().flags |= FL_MENU_DIVIDER;
            }
        }

        // Hierarchy & Directory navigation
        std::string target_drill_dir;
        if (!hit_dir.empty()) {
            target_drill_dir = hit_dir;
        } else if (!hit_image.empty()) {
            try {
                target_drill_dir = fs::path(hit_image).parent_path().string();
            } catch (...) {}
        }

        if (!target_drill_dir.empty()) {
            std::string canon_drill = normalize_path(target_drill_dir);
            std::string canon_current_filter = normalize_path(
                directory_filter_.empty() ? directory_ : directory_filter_);

            if (!canon_drill.empty() && canon_drill != canon_current_filter &&
                path_is_within(canon_drill, canon_current_filter)) {
                std::string folder_name = fs::path(target_drill_dir).filename().string();
                if (folder_name.empty()) folder_name = target_drill_dir;
                const ContainerKind target_ck = classify_container_file(target_drill_dir);
                const char* kind_prefix = (target_ck == ContainerKind::Pdf) ? "Zoom into PDF: \""
                    : (target_ck == ContainerKind::Djvu) ? "Zoom into DjVu: \""
                    : ((target_ck == ContainerKind::OfficeZip || target_ck == ContainerKind::LegacyDoc)
                        ? "Zoom into Document: \""
                        : (target_ck == ContainerKind::Archive) ? "Zoom into Archive: \""
                        : "Zoom into Folder: \"");
                std::string zoom_label = std::string(kind_prefix) + folder_name + "\"";
                items.push_back({zoom_label, 0, 0, [this, target_drill_dir]() {
                    apply_directory_filter(target_drill_dir);
                }});
                if (target_ck != ContainerKind::NotContainer && hit_image.empty()) {
                    const char* open_lbl = (target_ck == ContainerKind::Pdf) ? "Open Source PDF"
                        : (target_ck == ContainerKind::Djvu) ? "Open Source DjVu"
                        : ((target_ck == ContainerKind::OfficeZip || target_ck == ContainerKind::LegacyDoc)
                            ? "Open Source Document" : "Open Source Archive");
                    items.push_back({open_lbl, 0, 0, [this, target_drill_dir]() {
                        open_source_pdf(target_drill_dir);
                    }});
                }
            } else if (!hit_dir.empty() && is_container_file(hit_dir) && hit_image.empty()) {
                const ContainerKind hit_ck = classify_container_file(hit_dir);
                const char* open_lbl = (hit_ck == ContainerKind::Pdf) ? "Open Source PDF"
                    : (hit_ck == ContainerKind::Djvu) ? "Open Source DjVu"
                    : ((hit_ck == ContainerKind::OfficeZip || hit_ck == ContainerKind::LegacyDoc)
                        ? "Open Source Document" : "Open Source Archive");
                items.push_back({open_lbl, 0, 0, [this, hit_dir]() {
                    open_source_pdf(hit_dir);
                }});
            }
        }

        if (!directory_filter_.empty()) {
            std::string parent_label = "Go Up to Parent Directory (Esc)";
            try {
                fs::path cur_p = fs::canonical(directory_filter_);
                fs::path root_p = fs::canonical(directory_);
                if (cur_p.parent_path() == root_p || cur_p.parent_path().string().size() <= root_p.string().size()) {
                    parent_label = "Go Up to Root (" + root_p.filename().string() + ") (Esc)";
                } else {
                    parent_label = "Go Up to \"" + cur_p.parent_path().filename().string() + "\" (Esc)";
                }
            } catch (...) {}
            items.push_back({parent_label, 0, 0, [this]() {
                navigate_to_parent_directory();
            }});
            items.push_back({"Reset to Root Directory (Ctrl+R)", 0, 0, [this]() {
                reset_directory_filter();
            }});
        }

        if (!items.empty() && (items.back().flags & FL_MENU_DIVIDER) == 0) {
            items.back().flags |= FL_MENU_DIVIDER;
        }

        // Layout switching shortcuts
        if (active_layout_ == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
            items.push_back({"Switch to Justified Grid", FL_CTRL | '1', 0, [this]() {
                set_layout_mode(LayoutEngine::LayoutType::JUSTIFIED);
            }});
            items.push_back({"Switch to Flat Treemap", FL_CTRL | '2', 0, [this]() {
                set_layout_mode(LayoutEngine::LayoutType::TREEMAP);
            }});
        } else if (active_layout_ == LayoutEngine::LayoutType::JUSTIFIED) {
            items.push_back({"Switch to Hierarchical Treemap", FL_CTRL | '3', 0, [this]() {
                set_layout_mode(LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP);
            }});
            items.push_back({"Switch to Flat Treemap", FL_CTRL | '2', 0, [this]() {
                set_layout_mode(LayoutEngine::LayoutType::TREEMAP);
            }});
        } else {
            items.push_back({"Switch to Hierarchical Treemap", FL_CTRL | '3', 0, [this]() {
                set_layout_mode(LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP);
            }});
            items.push_back({"Switch to Justified Grid", FL_CTRL | '1', 0, [this]() {
                set_layout_mode(LayoutEngine::LayoutType::JUSTIFIED);
            }});
        }

        if (!items.empty() && (items.back().flags & FL_MENU_DIVIDER) == 0) {
            items.back().flags |= FL_MENU_DIVIDER;
        }

        int info_flag = FL_MENU_TOGGLE | (info_panel_visible_ ? FL_MENU_VALUE : 0);
        items.push_back({"Information Panel", 0, info_flag, [this]() {
            toggle_info_panel();
        }});
        int dedup_flag = FL_MENU_TOGGLE | (deduplicate_flat_views_ ? FL_MENU_VALUE : 0);
        items.push_back({"Deduplicate Copies in Flat Views", 0, dedup_flag, [this]() {
            deduplicate_flat_views_ = !deduplicate_flat_views_;
            scheduler_.invalidate_view(pipeline_);
            layout_dirty_ = true;
            rebuild_menu();
            recompute_layout(true);
        }});
        int pdf_flag = FL_MENU_TOGGLE | (include_pdfs_ ? FL_MENU_VALUE : 0);
        items.push_back({"Include Images Inside PDFs", 0, pdf_flag, [this]() {
            set_include_pdfs(!include_pdfs_);
        }});
        int office_flag = FL_MENU_TOGGLE | (include_office_ ? FL_MENU_VALUE : 0);
        items.push_back({"Include Images Inside Office Docs", 0, office_flag, [this]() {
            set_include_office(!include_office_);
        }});
        int archive_flag = FL_MENU_TOGGLE | (include_archives_ ? FL_MENU_VALUE : 0);
        items.push_back({"Include Images Inside Archives", 0, archive_flag, [this]() {
            set_include_archives(!include_archives_);
        }});
        items.push_back({"Open Directory... (Ctrl+O)", FL_CTRL | 'o', 0, [this]() {
            open_directory_dialog();
        }});
    }

    if (items.empty()) return;

    std::vector<Fl_Menu_Item> fl_items(items.size() + 1, Fl_Menu_Item{});

    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].is_submenu_end) {
            fl_items[i] = Fl_Menu_Item{};
            continue;
        }
        fl_items[i].text = items[i].text.c_str();
        fl_items[i].shortcut_ = items[i].shortcut;
        fl_items[i].flags = items[i].flags;
        fl_items[i].callback_ = [](Fl_Widget*, void* v) {
            auto* fn = static_cast<std::function<void()>*>(v);
            if (fn && *fn) (*fn)();
        };
        fl_items[i].user_data_ = &items[i].callback;
    }
    fl_items[items.size()] = Fl_Menu_Item{};

    const Fl_Menu_Item* picked = fl_items.data()->popup(screen_x, screen_y, nullptr, nullptr, nullptr);
    if (picked && picked->user_data()) {
        auto* fn = static_cast<std::function<void()>*>(picked->user_data());
        if (fn && *fn) (*fn)();
    }
}

void MainWindow::cancel_similarity() {
    sift_stop_requested_ = true;
    if (sift_thread_.joinable()) sift_thread_.join();
    sift_running_ = false;
    sift_complete_ = false;
    sift_snapshot_.reset();
}

void MainWindow::sort_by_sift_similarity(const std::string& query_filepath, bool high_accuracy) {
    const size_t id = store_.find_by_filepath(query_filepath);
    if (!store_.contains(id)) return;
    cancel_similarity();
    similarity_query_filepath_ = query_filepath;
    sift_query_id_ = id;
    current_sort_criteria_ = high_accuracy ? ImageStore::SortCriteria::SIMILARITY_ACCURATE : ImageStore::SortCriteria::SIMILARITY_FAST;
    sort_ascending_ = false;
    sift_snapshot_ = std::make_unique<ImageStore>(store_.snapshot());
    sift_stop_requested_ = false;
    sift_total_ = store_.size();
    sift_done_count_ = 0;
    sift_complete_ = false;
    sift_succeeded_ = false;
    sift_running_ = true;
    const auto db_path = db_path_;
    const int resolution = sift_thumbnail_size_;
    ImageStore* snapshot = sift_snapshot_.get();
    sift_thread_ = std::thread([this, snapshot, id, high_accuracy, db_path, resolution]() {
        try {
            DatabaseManager db;
            db.open(db_path);
            sift_succeeded_ = snapshot->sort_by_similarity(id, high_accuracy, &db,
                &sift_done_count_, resolution, &sift_stop_requested_);
        } catch (const std::exception& e) {
            std::cerr << "Similarity analysis failed: " << e.what() << std::endl;
        }
        sift_complete_.store(true);
    });
    update_statusbar();
}

void MainWindow::poll_similarity() {
    if (!sift_running_) return;
    if (!sift_complete_) {
        update_statusbar();
        return;
    }
    if (sift_thread_.joinable()) sift_thread_.join();
    sift_running_ = false;
    const bool applied = !sift_stop_requested_ && sift_succeeded_ &&
        store_.apply_similarity(*sift_snapshot_, sift_query_id_);
    sift_snapshot_.reset();
    if (applied) {
        current_selected_filepath_ = store_.get(sift_query_id_).filepath;
        viewport_->set_selected_image(sift_query_id_);
        scheduler_.invalidate_view(pipeline_);
        zoom_anchor_.invalidate();
        layout_dirty_ = true;
        viewport_->set_scroll_offset(0);
        recompute_layout(true);
    } else {
        current_sort_criteria_ = ImageStore::SortCriteria::ALPHABETICAL;
        store_.sort_entries(current_sort_criteria_, true);
        layout_dirty_ = true;
    }
    rebuild_menu();
    update_statusbar();
    if (!applied) statusbar_->copy_label(sift_stop_requested_ ?
        "  Similarity analysis cancelled." : "  Similarity analysis could not finish. Select an image and retry.");
}

void MainWindow::start_garbage_collection() {
    if (gc_running_) {
        fl_alert("Garbage collection is already running in the background.");
        return;
    }
    if (db_path_.empty()) {
        fl_alert("No active database to garbage collect.");
        return;
    }

    gc_stop_requested_ = false;
    gc_running_ = true;
    statusbar_->copy_label("  Garbage Collecting: Starting database check...");
    statusbar_->redraw();

    if (gc_thread_.joinable()) {
        gc_thread_.join();
    }

    std::string db_p = db_path_;
    std::string cache_d = cache_dir_;

    EventPublisher publisher(update_queue_, session_id_, &gc_stop_requested_);
    gc_thread_ = std::thread([this, db_p, cache_d, publisher]() {
        DatabaseManager db;
        int checked = 0, total = 0, pruned = -1;
        if (db.open(db_p)) {
            pruned = db.garbage_collect(
                cache_d,
                [publisher, &checked, &total](int chk, int tot, int prn) {
                    checked = chk;
                    total = tot;
                    publisher.enqueue(UpdateEvent::make_gc_progress(chk, tot, prn));
                },
                &gc_stop_requested_
            );
            db.close();
        }
        publisher.enqueue(UpdateEvent::make_gc_complete(checked, total, pruned));
    });
}

void MainWindow::open_pdf_export_dialog() {
    if (viewport_->selected_count() > 1) {
        const auto selected_ids = viewport_->get_selected_images();
        const int choice = fl_choice(
            "Export %zu selected images or the current view to PDF?",
            "Cancel", "Selected Images", "Current View", selected_ids.size());
        if (choice == 0) return;
        if (choice == 1) {
            ImageStore subset = store_.snapshot_subset(selected_ids);
            PDFExportDialog::show_dialog(subset, db_path_, active_layout_, treemap_metric_,
                                         directory_, "", false);
            return;
        }
    }
    if (!active_filter_.empty()) {
        auto filtered = store_.get_filtered_aspects(directory_filter_, false, &active_filter_);
        std::vector<size_t> ids;
        ids.reserve(filtered.size());
        for (const auto& p : filtered) ids.push_back(p.first);
        ImageStore subset = store_.snapshot_subset(ids);
        PDFExportDialog::show_dialog(subset, db_path_, active_layout_, treemap_metric_,
                                     directory_, directory_filter_, deduplicate_flat_views_);
        return;
    }
    PDFExportDialog::show_dialog(store_, db_path_, active_layout_, treemap_metric_,
                                 directory_, directory_filter_, deduplicate_flat_views_);
}

