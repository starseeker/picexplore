#include "main_window.h"
#include "pdf_export_dialog.h"
#include "../database.h"
#include "../pdf_image_provider.h"
#include "../djvu_image_reader.h"
#include "stb_image_write.h"
#include "../archive_image_provider.h"
#include "../view_config.h"
#include <FL/Fl.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/Fl_Menu_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_File_Chooser.H>
#include <FL/fl_ask.H>
#include <filesystem>
#include <thread>
#include <unordered_set>
#include <set>
#include <xxhash.h>

static constexpr int MENU_H = 25;
static constexpr int TOP_H = 61;
static constexpr int STATUS_H = 20;
static constexpr int SCROLL_W = 20;

namespace {

enum class MenuAction : uintptr_t {
    NONE = 0,
    SORT_ALPHA_ASC,
    SORT_ALPHA_DESC,
    SORT_SIZE_ASC,
    SORT_SIZE_DESC,
    SORT_DATE_ASC,
    SORT_DATE_DESC,
    SORT_EXIF_DATE_ASC,
    SORT_EXIF_DATE_DESC,
    SORT_AREA_ASC,
    SORT_AREA_DESC,
    SORT_ASPECT_ASC,
    SORT_ASPECT_DESC,
    SORT_DUP_DESC,
    SORT_DUP_ASC,
    SORT_SIFT_FAST,
    SORT_SIFT_ACCURATE,
    SIFT_RES_256,
    SIFT_RES_512,
    ZOOM_IN,
    ZOOM_OUT,
    ZOOM_RESET,
    TOGGLE_MINIMAP,
    TOGGLE_INFO_PANEL,
    INFO_FONT_11,
    INFO_FONT_14,
    INFO_FONT_18,
    INFO_FONT_24,
    INFO_FONT_CUSTOM,
    RESET_DIR_FILTER,
    LAYOUT_JUSTIFIED,
    LAYOUT_TREEMAP,
    LAYOUT_HIER_TREEMAP,
    METRIC_FILE_SIZE,
    METRIC_PIXEL_AREA,
    METRIC_DUP_COUNT,
    METRIC_EQUAL_SIZE,
    STYLE_FILE_COLORS,
    STYLE_ALL_THUMBS,
    STYLE_CUSHION,
    EXIT_VIEWER,
    TOGGLE_DEDUP_FLAT,
    TOGGLE_INCLUDE_PDFS,
    TOGGLE_INCLUDE_OFFICE,
    TOGGLE_INCLUDE_ARCHIVES,
    THRESH_1,
    THRESH_6,
    THRESH_8,
    THRESH_12,
    THRESH_16,
    THRESH_24,
    THRESH_32,
    THRESH_CUSTOM,
    FILE_OPEN_DIR,
    FILE_SAVE_WIN_SIZE,
    FILE_EXIT,
    FILE_GC_DB,
    FILE_CACHE_INFO,
    FILE_CLEAR_TILES,
    FILE_TILE_LIMIT_1G,
    FILE_TILE_LIMIT_4G,
    FILE_TILE_LIMIT_8G,
    FILE_TILE_LIMIT_UNLIMITED,
    FILE_RESCAN,
    FILE_EXPORT_PDF,
    VIEW_SAVE_CONFIG,
};

inline void* menu_action_data(MenuAction action) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(action));
}

} // namespace

void FileTypeLegendWidget::draw() {
    if (!visible()) return;
    fl_push_clip(x(), y(), w(), h());

    // Dark statusbar background
    fl_color(fl_rgb_color(28, 28, 28));
    fl_rectf(x(), y(), w(), h());

    auto entries = FileTypeColors::get_legend_entries();

    fl_font(FL_HELVETICA_BOLD, 9);
    int dot_sz = 8;
    int spacing = 10;
    int item_pad = 4;

    int total_w = 0;
    for (const auto& entry : entries) {
        int tw = 0, th = 0;
        fl_measure(entry.name.c_str(), tw, th, 0);
        total_w += dot_sz + item_pad + tw + spacing;
    }

    int cur_x = x() + w() - total_w;
    if (cur_x < x() + 4) cur_x = x() + 4;
    int cur_y = y() + (h() - dot_sz) / 2;

    for (const auto& entry : entries) {
        if (cur_x + dot_sz >= x() + w()) break;

        // Swatch
        fl_color(fl_rgb_color(entry.color.r, entry.color.g, entry.color.b));
        fl_rectf(cur_x, cur_y, dot_sz, dot_sz);

        fl_color(fl_rgb_color(std::max(0, entry.color.r / 2), std::max(0, entry.color.g / 2), std::max(0, entry.color.b / 2)));
        fl_rect(cur_x, cur_y, dot_sz, dot_sz);

        cur_x += dot_sz + item_pad;

        // Label
        int tw = 0, th = 0;
        fl_measure(entry.name.c_str(), tw, th, 0);
        fl_color(fl_rgb_color(175, 175, 175));
        fl_draw(entry.name.c_str(), cur_x, y() + (h() + th) / 2 - 2);

        cur_x += tw + spacing;
    }

    fl_pop_clip();
}

MainWindow::MainWindow(int w, int h, const char* title, const std::string& directory, const std::string& db_path)
    : Fl_Double_Window(w, h, title), directory_(normalize_path(directory)), db_path_(db_path), explicit_db_path_(db_path) {

    settings_.load();
    hierarchy_thumbnail_threshold_ = settings_.hierarchy_thumbnail_threshold;
    if (hierarchy_thumbnail_threshold_ <= 0.0) hierarchy_thumbnail_threshold_ = 1.0;
    deduplicate_flat_views_ = settings_.deduplicate_flat_views;
    include_pdfs_ = settings_.include_pdfs;
    include_office_ = settings_.include_office;
    include_archives_ = settings_.include_archives;
    sift_thumbnail_size_ = settings_.sift_thumbnail_size;
    info_panel_visible_ = settings_.info_panel_visible;
    if (settings_.info_panel_width >= 160 && settings_.info_panel_width <= 4096) {
        info_panel_width_ = settings_.info_panel_width;
    }

    if (!view_config::parse_layout_type(settings_.default_layout, active_layout_)) {
        const std::string l_lower = view_config::to_lower_ascii(settings_.default_layout);
        active_layout_ = (l_lower == "flat")
            ? LayoutEngine::LayoutType::TREEMAP
            : LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP;
    }

    if (!view_config::parse_treemap_metric(settings_.default_treemap_metric, treemap_metric_)) {
        treemap_metric_ = LayoutEngine::TreemapMetric::FILE_SIZE;
    }

    const std::string s_lower = view_config::to_lower_ascii(settings_.default_treemap_style);
    if (s_lower == "cushion" || s_lower == "cushion-treemap" || s_lower == "cushion_treemap") {
        treemap_style_ = VirtualViewport::TreemapRenderStyle::CUSHION_TREEMAP;
    } else if (s_lower == "file-type-colors" || s_lower == "file_type_colors" || s_lower == "colors") {
        treemap_style_ = VirtualViewport::TreemapRenderStyle::FILE_TYPE_COLORS;
    } else {
        treemap_style_ = VirtualViewport::TreemapRenderStyle::ALL_THUMBNAILS;
    }

    if (settings_.default_row_height >= 50.0 && settings_.default_row_height <= 800.0) {
        target_height_ = settings_.default_row_height;
    }

    apply_sort_order_string(settings_.default_sort_order);

    // Create ~/.cache/picexplore for tiles
    cache_dir_ = AppSettings::get_cache_dir();

    int vp_h = h - TOP_H - STATUS_H;

    color(fl_rgb_color(38, 38, 38));
    box(FL_FLAT_BOX);

    menubar_ = new Fl_Menu_Bar(0, 0, w, MENU_H);
    menubar_->box(FL_FLAT_BOX);
    menubar_->color(fl_rgb_color(28, 28, 28));
    menubar_->textcolor(fl_rgb_color(220, 220, 220));
    menubar_->selection_color(fl_rgb_color(60, 160, 255));

    toolbar_background_ = new Fl_Box(0, MENU_H, w, TOP_H - MENU_H);
    toolbar_background_->box(FL_FLAT_BOX);
    toolbar_background_->color(fl_rgb_color(45, 45, 45));
    up_button_ = new Fl_Button(6, MENU_H + 5, 36, 26, "Up");
    up_button_->tooltip("Parent folder (Alt+Up)");
    up_button_->shortcut(FL_ALT | FL_Up);
    up_button_->callback([](Fl_Widget*, void* data) {
        auto* win = static_cast<MainWindow*>(data);
        if (win->viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) win->exit_single_image_mode();
        else win->navigate_to_parent_directory();
    }, this);
    breadcrumbs_ = new Fl_Menu_Button(48, MENU_H + 5, std::max(40, w - 650), 26);
    breadcrumbs_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_CLIP);

    search_input_ = new Fl_Input(w - 596, MENU_H + 5, 160, 26);
    search_input_->tooltip("Filter by filename or path (Ctrl+F; Esc clears)");
    search_input_->when(FL_WHEN_CHANGED);
    search_input_->box(FL_FLAT_BOX);
    search_input_->color(fl_rgb_color(34, 34, 34));
    search_input_->textcolor(FL_WHITE);
    search_input_->cursor_color(FL_WHITE);
    search_input_->textsize(12);
    search_input_->callback([](Fl_Widget*, void* data) {
        static_cast<MainWindow*>(data)->apply_search_filter();
    }, this);

    clear_filter_button_ = new Fl_Button(w - 434, MENU_H + 5, 22, 26, "x");
    clear_filter_button_->tooltip("Clear search/type filter");
    clear_filter_button_->callback([](Fl_Widget*, void* data) {
        auto* win = static_cast<MainWindow*>(data);
        win->clear_search_filter();
        win->viewport_->take_focus();
    }, this);

    format_filter_choice_ = new Fl_Choice(w - 408, MENU_H + 5, 108, 26);
    format_filter_choice_->tooltip("Filter by file type or status");
    format_filter_choice_->add("All types|JPG|PNG|WebP|TIFF|PDF|DjVu|JP2|AVIF|JXL|HEIC|GIF|PSD|BMP\\/PNM|RAW|SVG|Duplicates|Errors");
    format_filter_choice_->value(0);
    format_filter_choice_->callback([](Fl_Widget*, void* data) {
        auto* win = static_cast<MainWindow*>(data);
        win->apply_search_filter();
        win->viewport_->take_focus();
    }, this);

    layout_choice_ = new Fl_Choice(w - 248, MENU_H + 5, 150, 26, "Layout:");
    layout_choice_->add("Gallery|Flat treemap|Folder treemap");
    layout_choice_->callback([](Fl_Widget* widget, void* data) {
        auto* win = static_cast<MainWindow*>(data);
        if (win->viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) win->exit_single_image_mode();
        win->set_layout_mode(static_cast<LayoutEngine::LayoutType>(static_cast<Fl_Choice*>(widget)->value()));
        win->viewport_->take_focus();
    }, this);
    retry_button_ = new Fl_Button(w - 92, MENU_H + 5, 86, 26, "Rescan");
    retry_button_->tooltip("Rescan and retry (F5)");
    retry_button_->callback([](Fl_Widget*, void* data) { static_cast<MainWindow*>(data)->rescan_and_retry(); }, this);
    for (Fl_Widget* widget : std::initializer_list<Fl_Widget*>{
             up_button_, breadcrumbs_, clear_filter_button_, format_filter_choice_, layout_choice_, retry_button_}) {
        widget->color(fl_rgb_color(58, 58, 58));
        widget->labelcolor(fl_rgb_color(230, 230, 230));
        widget->labelsize(12);
    }
    breadcrumbs_->textcolor(FL_WHITE);
    format_filter_choice_->textcolor(FL_WHITE);
    format_filter_choice_->textsize(12);
    layout_choice_->textcolor(FL_WHITE);
    layout_choice_->textsize(12);

    viewport_  = new VirtualViewport(0, TOP_H, w, vp_h, store_);
    viewport_->set_hierarchy_thumbnail_threshold(hierarchy_thumbnail_threshold_);
    viewport_->set_treemap_render_style(treemap_style_);
    viewport_->set_show_minimap(settings_.show_minimap);
    scrollbar_ = new Fl_Scrollbar(w - SCROLL_W, TOP_H, SCROLL_W, vp_h);
    scrollbar_->type(FL_VERTICAL);
    scrollbar_->box(FL_FLAT_BOX);
    scrollbar_->color(fl_rgb_color(32, 32, 32));
    scrollbar_->selection_color(fl_rgb_color(70, 70, 70));
    scrollbar_->labelcolor(fl_rgb_color(210, 210, 210));
    scrollbar_->callback(scroll_cb, this);
    scrollbar_->hide();

    info_panel_ = new InfoPanel(w - info_panel_width_, TOP_H, info_panel_width_, vp_h);
    if (settings_.info_panel_font_size >= 8 && settings_.info_panel_font_size <= 48) {
        info_panel_->set_font_size(settings_.info_panel_font_size);
    }
    if (info_panel_visible_) {
        info_panel_->show();
    } else {
        info_panel_->hide();
    }
    info_panel_->set_root_dir(directory_);

    // Status bar at the very bottom
    statusbar_ = new Fl_Box(0, TOP_H + vp_h, w, STATUS_H, "");
    statusbar_->box(FL_FLAT_BOX);
    statusbar_->color(fl_rgb_color(28, 28, 28));
    statusbar_->labelcolor(fl_rgb_color(180, 180, 180));
    statusbar_->labelsize(12);
    statusbar_->labelfont(FL_HELVETICA);
    statusbar_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

    statusbar_hint_ = new Fl_Box(w - 220, TOP_H + vp_h, 220, STATUS_H, "");
    statusbar_hint_->box(FL_FLAT_BOX);
    statusbar_hint_->color(fl_rgb_color(28, 28, 28));
    statusbar_hint_->labelcolor(fl_rgb_color(150, 190, 240));
    statusbar_hint_->labelsize(12);
    statusbar_hint_->labelfont(FL_HELVETICA);
    statusbar_hint_->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
    statusbar_hint_->hide();

    legend_widget_ = new FileTypeLegendWidget(w - 420, TOP_H + vp_h, 420, STATUS_H);
    legend_widget_->hide();

    // Wire info panel breadcrumb → directory filter
    // Only fires when info panel is already visible (panel must be shown to click it).
    info_panel_->on_dir_clicked = [this](const std::string& dir) {
        if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
            exit_single_image_mode();
        }
        apply_directory_filter(dir);
    };

    info_panel_->on_file_clicked = [this](const std::string& filepath) {
        size_t idx = store_.find_by_filepath(filepath);
        if (idx != (size_t)-1) {
            enter_single_image_mode(idx, filepath);
        }
    };

    info_panel_->on_scroll_to_image = [this](const std::string& filepath) {
        size_t idx = store_.find_by_filepath(filepath);
        if (idx != (size_t)-1) {
            int target_y = viewport_->scroll_to_image(idx);
            scrollbar_->value(target_y);
            viewport_->set_scroll_offset(target_y);
            reprioritize_thumbnails();
        }
    };

    info_panel_->on_duplicate_clicked = [this](const std::string& path) {
        size_t idx = store_.find_by_filepath(path);
        if (idx != (size_t)-1) {
            namespace fs = std::filesystem;
            if (!directory_filter_.empty()) {
                std::string prefix = fs::path(directory_filter_).lexically_normal().string();
                if (!prefix.empty() && prefix.back() != '/' && prefix.back() != '\\') prefix += '/';
                std::string norm = fs::path(path).lexically_normal().string();
                if (norm.find(prefix) != 0 && norm != fs::path(directory_filter_).lexically_normal().string()) {
                    reset_directory_filter();
                }
            }
            if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
                // Single image mode
                enter_single_image_mode(idx, path);
            } else {
                // Grid mode
                int target_y = viewport_->scroll_to_image(idx);
                scrollbar_->value(target_y);
                viewport_->set_scroll_offset(target_y);
                viewport_->set_selected_image(idx);
                current_selected_filepath_ = path;
                const auto& entry = store_.get(idx);
                info_panel_->display_info(entry, store_.get_filepaths_for_hash(entry.content_hash, path));
                reprioritize_thumbnails();
            }
        }
    };

    info_panel_->on_duplicate_double_clicked = [this](const std::string& path) {
        size_t idx = store_.find_by_filepath(path);
        if (idx != (size_t)-1) {
            enter_single_image_mode(idx, path);
        }
    };

    info_panel_->on_exit_image_view = [this]() {
        exit_single_image_mode();
    };

    viewport_->on_image_clicked = [this](const std::string& path) {
        if (path.empty()) {
            current_selected_filepath_.clear();
            viewport_->set_selected_image((size_t)-1);
            if (info_panel_visible_) {
                info_panel_->clear_info();
            }
            return;
        }
        size_t idx = store_.find_by_filepath(path);
        if (idx != (size_t)-1) {
            if (viewport_->get_selected_image() == idx) {
                // Clicking already selected image unselects it
                current_selected_filepath_.clear();
                viewport_->set_selected_image((size_t)-1);
                if (info_panel_visible_) {
                    info_panel_->clear_info();
                }
            } else {
                current_selected_filepath_ = path;
                auto& entry = store_.get(idx);
                if (info_panel_visible_) {
                    info_panel_->display_info(entry, store_.get_filepaths_for_hash(entry.content_hash, path));
                }
                viewport_->set_selected_image(idx);
            }
        }
    };

    viewport_->on_gallery_scroll = [this](int offset) {
        scrollbar_->value(offset);
        reprioritize_thumbnails();
    };
    viewport_->on_image_double_clicked = [this](const std::string& path) {
        size_t idx = store_.find_by_filepath(path);
        if (idx != (size_t)-1) {
            enter_single_image_mode(idx, path);
        }
    };

    viewport_->on_exit_single_image = [this]() {
        exit_single_image_mode();
    };

    viewport_->on_navigate_single_image = [this](int delta) {
        navigate_single_image(delta);
    };

    viewport_->on_directory_clicked = [this](const std::string& dir) {
        apply_directory_filter(dir);
    };

    viewport_->on_escape_pressed = [this]() {
        handle_escape();
    };

    viewport_->on_selection_changed = [this]() {
        size_t sel = viewport_->get_selected_image();
        if (sel != static_cast<size_t>(-1) && store_.contains(sel)) {
            const auto& entry = store_.get(sel);
            current_selected_filepath_ = entry.filepath;
            if (info_panel_visible_) {
                info_panel_->display_info(entry, store_.get_filepaths_for_hash(entry.content_hash, entry.filepath));
            }
        } else {
            current_selected_filepath_.clear();
            if (info_panel_visible_) {
                info_panel_->clear_info();
            }
        }
        update_statusbar();
    };

    viewport_->on_animation_state_changed = [this](size_t frame_idx, size_t total_frames, bool playing) {
        if (viewport_->current_mode() != VirtualViewport::ViewMode::SINGLE_IMAGE) return;
        const size_t idx = viewport_->current_single_image();
        std::string filename = store_.contains(idx)
            ? std::filesystem::path(store_.get(idx).filepath).filename().string()
            : "Image";
        std::string label = "  Viewing: " + filename + "  [Frame " +
            std::to_string(frame_idx + 1) + "/" + std::to_string(total_frames) +
            (playing ? " - Playing]" : " - Paused]");
        statusbar_->copy_label(label.c_str());
        statusbar_->redraw();
        statusbar_hint_->copy_label("Space: Play/Pause  |  ,/.: Step  |  Esc: Exit  ");
        statusbar_hint_->redraw();
    };

    viewport_->on_context_menu = [this](int sx, int sy, const std::string& hit_image, const std::string& hit_dir) {
        show_context_menu(sx, sy, hit_image, hit_dir);
    };

    end();
    resizable(this);
}

MainWindow::~MainWindow() {
    if (settings_.save_window_size) {
        settings_.window_width = w();
        settings_.window_height = h();
        settings_.window_x = x();
        settings_.window_y = y();
        settings_.save();
    }
    Fl::remove_timeout(timer_cb, this);
    stop_session();
}

void MainWindow::stop_session() {
    gc_stop_requested_ = true;
    if (gc_thread_.joinable()) gc_thread_.join();
    gc_running_ = false;
    cancel_similarity();
    ++viewer_request_;
    viewport_->set_tile_manager(nullptr, "", 0, 0);
    session_.stop();
    scanner_ = nullptr;
    pipeline_ = nullptr;
    full_res_loader_ = nullptr;
    tile_manager_ = nullptr;
    watcher_ = nullptr;
    db_ = nullptr;
    UpdateEvent obsolete;
    while (update_queue_.try_dequeue(obsolete)) {}
    watch_status_.clear();
    watch_status_until_ = {};
}

void MainWindow::set_scan_scope(bool recursive, std::vector<std::string> explicit_files) {
    recursive_ = recursive;
    has_explicit_files_ = !explicit_files.empty();
    open_single_image_on_start_ = (explicit_files.size() == 1 && !is_container_file(explicit_files[0]));
    explicit_files_ = std::move(explicit_files);
}

void MainWindow::set_include_pdfs(bool include_pdfs) {
    if (include_pdfs_ == include_pdfs) return;
    include_pdfs_ = include_pdfs;
    if (!include_pdfs_ && !directory_filter_.empty() && is_pdf_file(directory_filter_)) {
        directory_filter_.clear();
    }
    if (session_.active()) {
        rebuild_menu();
        rescan_and_retry();
    } else if (menubar_) {
        rebuild_menu();
    }
}

void MainWindow::set_include_office(bool include_office) {
    if (include_office_ == include_office) return;
    include_office_ = include_office;
    if (!include_office_ && !directory_filter_.empty() && is_office_container_file(directory_filter_)) {
        directory_filter_.clear();
    }
    if (session_.active()) {
        rebuild_menu();
        rescan_and_retry();
    } else if (menubar_) {
        rebuild_menu();
    }
}

void MainWindow::set_include_archives(bool include_archives) {
    if (include_archives_ == include_archives) return;
    include_archives_ = include_archives;
    if (!include_archives_ && !directory_filter_.empty() && is_archive_file(directory_filter_)) {
        directory_filter_.clear();
    }
    if (session_.active()) {
        rebuild_menu();
        rescan_and_retry();
    } else if (menubar_) {
        rebuild_menu();
    }
}

void MainWindow::start() {
    if (session_.active()) return;
    
    // Resolve database path
    if (db_path_.empty()) {
        db_path_ = AppSettings::resolve_db_path(explicit_db_path_, directory_);
    }
    if (info_panel_) info_panel_->set_database_path(db_path_);

    std::cout << "Using database: " << db_path_ << std::endl;
    
    ++session_id_;
    CatalogSession::Config cfg;
    cfg.directory = directory_;
    cfg.db_path = db_path_;
    cfg.cache_dir = cache_dir_;
    cfg.recursive = recursive_;
    cfg.include_pdfs = include_pdfs_;
    cfg.include_office = include_office_;
    cfg.include_archives = include_archives_;
    cfg.has_explicit_files = has_explicit_files_;
    cfg.explicit_files = explicit_files_;
    cfg.tile_cache_max_bytes = static_cast<uint64_t>(std::max(0, settings_.tile_cache_max_mb)) * 1024ULL * 1024ULL;
    std::string session_err;
    session_.start(cfg, session_id_, store_, update_queue_, &session_err);
    if (!session_err.empty()) {
        background_error_ = session_err;
    }
    db_ = session_.db();
    full_res_loader_ = session_.full_res();
    tile_manager_ = session_.tiles();
    pipeline_ = session_.pipeline();
    watcher_ = session_.watcher();
    scanner_ = session_.scanner();

    resize(x(), y(), w(), h());
    update_statusbar();
    rebuild_menu();

    if (open_single_image_on_start_ && explicit_files_.size() == 1 && store_.size() == 0) {
        const std::string& single_path = explicit_files_[0];
        FileStamp stamp;
        int img_w = 0, img_h = 0;
        if (read_file_stamp(single_path, stamp) && get_image_info(single_path, &img_w, &img_h) &&
            img_w > 0 && img_h > 0) {
            open_single_image_on_start_ = false;
            std::string hash;
            if (db_ && db_->is_open()) {
                db_->get_valid_hash_for_path(single_path, hash);
            }
            double ar = static_cast<double>(img_w) / img_h;
            size_t idx = store_.add_image(single_path, ar, img_w, img_h, stamp.size,
                                          stamp.modified_ns / 1000000000, hash, stamp);
            recompute_layout(false);
            enter_single_image_mode(idx, single_path);
        }
    }

    if (!timer_started_) {
        Fl::add_timeout(0.016, timer_cb, this);
        timer_started_ = true;
    }
}

// ── filter helpers ─────────────────────────────────────────────────────────

void MainWindow::enter_single_image_mode(size_t raw_idx, const std::string& filepath) {
    if (!store_.contains(raw_idx)) return;
    ++viewer_request_;
    if (tile_manager_) tile_manager_->cancel();
    if (full_res_loader_) full_res_loader_->cancel();
    pre_viewer_filter_ = directory_filter_;
    viewport_->enter_single_image(raw_idx);

    auto& entry = store_.get(raw_idx);

    const int screen_dim = std::max(w(), h());
    const int orig_max = std::max(entry.original_width, entry.original_height);
    const int desired_overview = (orig_max > 0)
        ? std::min(orig_max, std::max(screen_dim, 1024))
        : std::max(screen_dim, 1024);
    const ThumbQuality target_quality = canonical_thumb_quality(std::min(2048, desired_overview));

    current_selected_filepath_ = filepath;
    if (info_panel_visible_) {
        info_panel_->display_info(entry, store_.get_filepaths_for_hash(entry.content_hash, filepath));
    }

    if (static_cast<int>(entry.scaled.quality) < static_cast<int>(target_quality) || entry.scaled.rgb_data.empty()) {
        entry.last_requested_generation = scheduler_.generation();
        queue_thumbnail(raw_idx, filepath, entry.content_hash, target_quality, true,
                        scheduler_.generation(), 0, 0, entry.revision);
    }

    const ImageProbe probe = probe_image(filepath);
    const int eff_w = entry.original_width > 0 ? entry.original_width : probe.width;
    const int eff_h = entry.original_height > 0 ? entry.original_height : probe.height;
    const int64_t eff_pixels = static_cast<int64_t>(eff_w) * eff_h;
    const bool wants_tiles = (eff_pixels > 64000000LL || eff_w > 8192 || eff_h > 8192 ||
                              (parse_virtual_image_path(filepath).is_virtual &&
                               probe.format != ImageFormat::JPEG && eff_pixels > 32000000LL));
    const bool use_tiles = wants_tiles && probe.supports_tiles;

    if (use_tiles && tile_manager_) {
        // Look up cached hash from LMDB only; if absent, TileManager hashes off the UI thread.
        if (entry.content_hash.empty() && db_ && db_->is_open()) {
            db_->get_valid_hash_for_path(filepath, entry.content_hash);
        }
        std::string label = "  Viewing: " + std::filesystem::path(filepath).filename().string() + "  [Generating Map...]";
        statusbar_->copy_label(label.c_str());
        viewport_->set_tile_manager(tile_manager_, entry.content_hash, eff_w, eff_h);
        tile_manager_->request_tiles(raw_idx, filepath, entry.content_hash, entry.revision, viewer_request_);
    } else if (full_res_loader_) {
        viewport_->set_tile_manager(nullptr, "", eff_w, eff_h);
        full_res_loader_->request(raw_idx, filepath, entry.revision, viewer_request_);
        std::string filename = std::filesystem::path(filepath).filename().string();
        std::string label = "  Viewing: " + filename + "  [Loading full resolution...]";
        statusbar_->copy_label(label.c_str());
    }
    
    int vp_h = h() - TOP_H - STATUS_H;
    int info_w = std::clamp(info_panel_width_, 160, std::max(160, w() - 200));
    int vp_w = w();
    if (info_panel_visible_) vp_w -= info_w;

    statusbar_->resize(0, TOP_H + vp_h, w() - 280, STATUS_H);
    statusbar_hint_->resize(w() - 280, TOP_H + vp_h, 280, STATUS_H);
    statusbar_hint_->copy_label("Left/Right: Prev/Next  |  Esc: Exit  ");
    statusbar_hint_->show();
    statusbar_->redraw();
    statusbar_hint_->redraw();

    scrollbar_->hide();
    info_panel_->set_single_image_mode(true);
    viewport_->resize(0, TOP_H, vp_w, vp_h); // Expand over scrollbar
    rebuild_menu();
}

void MainWindow::navigate_single_image(int delta) {
    if (viewport_->current_mode() != VirtualViewport::ViewMode::SINGLE_IMAGE) return;
    if (layout_result_.boxes.empty()) return;

    size_t current_idx = viewport_->current_single_image();
    
    int current_pos = -1;
    for (size_t i = 0; i < layout_result_.boxes.size(); ++i) {
        if (layout_result_.boxes[i].image_index == current_idx) {
            current_pos = static_cast<int>(i);
            break;
        }
    }

    if (current_pos == -1) {
        current_pos = 0;
    }

    int next_pos = current_pos + delta;
    if (next_pos < 0 || next_pos >= static_cast<int>(layout_result_.boxes.size())) {
        // Stop at boundaries rather than wrapping around
        return;
    }

    while (next_pos >= 0 && next_pos < static_cast<int>(layout_result_.boxes.size()) &&
           !store_.contains(layout_result_.boxes[next_pos].image_index)) next_pos += delta > 0 ? 1 : -1;
    if (next_pos < 0 || next_pos >= static_cast<int>(layout_result_.boxes.size())) return;
    size_t next_raw_idx = layout_result_.boxes[next_pos].image_index;
    const std::string next_path = store_.get(next_raw_idx).filepath;

    viewport_->set_selected_image(next_raw_idx);
    enter_single_image_mode(next_raw_idx, next_path);
}

void MainWindow::exit_single_image_mode() {
    if (tile_manager_) tile_manager_->cancel();
    ++viewer_request_;
    viewport_->exit_single_image();
    info_panel_->set_single_image_mode(false);
    directory_filter_ = pre_viewer_filter_;
    full_res_loader_->cancel();
    
    int vp_h = h() - TOP_H - STATUS_H;
    statusbar_hint_->copy_label("");
    statusbar_hint_->hide();
    statusbar_->resize(0, TOP_H + vp_h, w(), STATUS_H);

    int info_w = std::clamp(info_panel_width_, 160, std::max(160, w() - 200));
    int vp_w = w();
    if (info_panel_visible_) vp_w -= info_w;

    if (active_layout_ == LayoutEngine::LayoutType::TREEMAP || active_layout_ == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        scrollbar_->hide();
        viewport_->resize(0, TOP_H, vp_w, vp_h);
    } else {
        scrollbar_->show();
        int content_w = std::max(vp_w - SCROLL_W, 10);
        viewport_->resize(0, TOP_H, content_w, vp_h);
        scrollbar_->resize(content_w, TOP_H, SCROLL_W, vp_h);
    }
    
    scheduler_.invalidate_view(pipeline_);
    update_statusbar();
    rebuild_menu();
    recompute_layout();

    size_t sel = viewport_->get_selected_image();
    if (sel != (size_t)-1) {
        if (active_layout_ == LayoutEngine::LayoutType::JUSTIFIED) {
            int target_y = viewport_->scroll_to_image(sel);
            viewport_->set_scroll_offset(target_y);
            scrollbar_->value(target_y);
        }
        reprioritize_thumbnails();
    }
}

void MainWindow::apply_directory_filter(const std::string& dir) {
    namespace fs = std::filesystem;
    std::string canon_dir = dir;
    try {
        canon_dir = fs::canonical(dir).string();
    } catch (...) {}

    std::string canon_root = directory_;
    try {
        canon_root = fs::canonical(directory_).string();
    } catch (...) {}

    if (dir.empty() || canon_dir == canon_root || !path_is_within(canon_dir, canon_root)) {
        directory_filter_.clear();
    } else {
        directory_filter_ = normalize_path(dir);
    }

    scheduler_.invalidate_view(pipeline_);
    zoom_anchor_.invalidate();
    layout_dirty_ = true;
    viewport_->set_scroll_offset(0);
    scrollbar_->value(0);
    update_statusbar();
    recompute_layout(true);
}

void MainWindow::reset_directory_filter() {
    directory_filter_.clear();
    scheduler_.invalidate_view(pipeline_);
    zoom_anchor_.invalidate();
    layout_dirty_ = true;
    viewport_->set_scroll_offset(0);
    scrollbar_->value(0);
    update_statusbar();
    recompute_layout(true);
}

void MainWindow::navigate_to_parent_directory() {
    if (directory_filter_.empty()) return;

    namespace fs = std::filesystem;
    try {
        fs::path cur_p = fs::canonical(directory_filter_);
        fs::path root_p = fs::canonical(directory_);
        if (cur_p == root_p || !cur_p.has_parent_path()) {
            reset_directory_filter();
            return;
        }
        fs::path parent_p = cur_p.parent_path();
        std::string canon_parent = fs::canonical(parent_p).string();
        std::string canon_root = root_p.string();
        if (canon_parent == canon_root || !path_is_within(canon_parent, canon_root)) {
            reset_directory_filter();
        } else {
            apply_directory_filter(parent_p.string());
        }
    } catch (...) {
        reset_directory_filter();
    }
}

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

void MainWindow::set_hierarchy_thumbnail_threshold(double threshold) {
    if (threshold < 1.0) threshold = 1.0;
    if (threshold > 256.0) threshold = 256.0;
    hierarchy_thumbnail_threshold_ = threshold;
    viewport_->set_hierarchy_thumbnail_threshold(threshold);

    scheduler_.invalidate_view(pipeline_);
    layout_dirty_ = true;
    rebuild_menu();
    recompute_layout(true);
}

void MainWindow::apply_search_filter() {
    active_filter_ = ImageFilter{};
    if (search_input_ && search_input_->value()) {
        active_filter_.query = search_input_->value();
    }
    static const char* kFormatCats[] = {
        "", "JPG", "PNG", "WEBP", "TIFF", "PDF", "DJVU", "JP2",
        "AVIF", "JXL", "HEIC", "GIF", "PSD", "BMP", "RAW", "SVG"
    };
    const int choice_idx = format_filter_choice_ ? format_filter_choice_->value() : 0;
    if (choice_idx >= 1 && choice_idx < static_cast<int>(sizeof(kFormatCats) / sizeof(kFormatCats[0]))) {
        active_filter_.format_category = kFormatCats[choice_idx];
    } else if (choice_idx == 16) {
        active_filter_.duplicates_only = true;
    } else if (choice_idx == 17) {
        active_filter_.errors_only = true;
    }
    scheduler_.invalidate_view(pipeline_);
    zoom_anchor_.invalidate();
    viewport_->set_scroll_offset(0);
    scrollbar_->value(0);
    layout_dirty_ = true;
    recompute_layout(true);
}

void MainWindow::clear_search_filter() {
    if (search_input_) search_input_->value("");
    if (format_filter_choice_) format_filter_choice_->value(0);
    if (!active_filter_.empty()) {
        apply_search_filter();
    }
}

void MainWindow::handle_escape() {
    if (sift_running_) {
        sift_stop_requested_ = true;
        return;
    }
    if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
        exit_single_image_mode();
    } else if (!active_filter_.empty()) {
        clear_search_filter();
        viewport_->take_focus();
    } else if (!directory_filter_.empty()) {
        navigate_to_parent_directory();
    } else if (viewport_->selected_count() > 0 || viewport_->get_selected_image() != (size_t)-1) {
        viewport_->clear_selection();
        current_selected_filepath_.clear();
        if (info_panel_visible_) {
            info_panel_->clear_info();
        }
        update_statusbar();
    }
}

void MainWindow::toggle_info_panel() {
    info_panel_visible_ = !info_panel_visible_;
    rebuild_menu();
    resize(x(), y(), w(), h());
    if (info_panel_visible_) {
        size_t sel = viewport_->get_selected_image();
        if (sel != (size_t)-1 && store_.contains(sel)) {
            const auto& entry = store_.get(sel);
            info_panel_->display_info(entry, store_.get_filepaths_for_hash(entry.content_hash, entry.filepath));
        }
    }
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
                if (target_ck != ContainerKind::None && hit_image.empty()) {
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

void MainWindow::update_statusbar() {
    update_navigation();
    const auto& diagnostic = background_error_.empty() ? watch_status_ : background_error_;
    statusbar_->copy_tooltip(diagnostic.empty() ? nullptr : diagnostic.c_str());
    if (!background_error_.empty()) {
        statusbar_->copy_label(background_error_.c_str());
        statusbar_->redraw();
        return;
    }
    if (!watch_status_.empty() && std::chrono::steady_clock::now() < watch_status_until_) {
        statusbar_->copy_label(watch_status_.c_str());
        statusbar_->redraw();
        return;
    }
    if (gc_running_) return;
    if (sift_running_) {
        const std::string label = "  Finding similar images: " + std::to_string(sift_done_count_.load()) +
            " / " + std::to_string(sift_total_) + "  |  Esc: Cancel";
        statusbar_->copy_label(label.c_str());
        return;
    }
    std::string label;
    
    if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
        size_t idx = viewport_->current_single_image();
        if (store_.contains(idx)) {
            std::string filename = std::filesystem::path(store_.get(idx).filepath).filename().string();
            label = "  Viewing: " + filename;
        } else {
            label = "  Viewing Image";
        }
        statusbar_->copy_label(label.c_str());
        statusbar_->redraw();
        return;
    }

    size_t total_images = store_.size();
    size_t shown_count = layout_result_.boxes.size();
    bool is_flat = (active_layout_ == LayoutEngine::LayoutType::JUSTIFIED || active_layout_ == LayoutEngine::LayoutType::TREEMAP);
    bool is_deduped = (is_flat && deduplicate_flat_views_ && shown_count > 0 && shown_count < total_images);

    if (!directory_filter_.empty()) {
        // Show the filter as a path relative to the launch root for brevity
        namespace fs = std::filesystem;
        std::string rel;
        try {
            rel = fs::relative(directory_filter_, std::filesystem::path(directory_).parent_path()).string();
        } catch (...) {
            rel = directory_filter_;
        }
        auto filtered = store_.get_filtered_aspects(directory_filter_, false, &active_filter_);
        if (is_deduped) {
            label = "  Filter: " + rel + "/ (" + std::to_string(shown_count) + " unique of " + std::to_string(filtered.size()) + " images)";
        } else {
            label = "  Filter: " + rel + "/ (" + std::to_string(filtered.size()) + " of " + std::to_string(total_images) + (total_images == 1 ? " image)" : " images)");
        }
    } else if (!active_filter_.empty()) {
        label = "  Showing " + std::to_string(shown_count) + " of " + std::to_string(total_images) +
                (total_images == 1 ? " image (filtered)" : " images (filtered)");
    } else {
        if (total_images == 0 && !scan_complete_) {
            label = "  Scanning...";
        } else if (is_deduped) {
            label = "  " + std::to_string(shown_count) + " unique (" + std::to_string(total_images) + (total_images == 1 ? " image)" : " images)");
        } else {
            label = "  " + std::to_string(total_images) + (total_images == 1 ? " image" : " images");
        }
    }
    
    // Append database build status if in progress
    int pending = pending_db_build_.size();
    int completed = db_build_total_ - pending;
    bool building = (db_build_total_ > 0 && completed < db_build_total_);
    
    if (building) {
        label += "   |   Building Thumbnails: " + std::to_string(std::max(0, completed)) + " / " + std::to_string(db_build_total_);
        if (!scan_complete_) {
            label += " (Scanning...)";
        }
    } else if (!scan_complete_) {
        label += "   |   Scanning...";
    }
    
    if (viewport_->selected_count() > 1) {
        label += "   |   Selected: " + std::to_string(viewport_->selected_count());
    }

    if (current_sort_criteria_ == ImageStore::SortCriteria::SIMILARITY_FAST ||
        current_sort_criteria_ == ImageStore::SortCriteria::SIMILARITY_ACCURATE) {
        std::string mode_str = (current_sort_criteria_ == ImageStore::SortCriteria::SIMILARITY_ACCURATE) ? "High Accuracy" : "Fast";
        std::string q_name = std::filesystem::path(similarity_query_filepath_).filename().string();
        label += "   |   SIFT (" + mode_str + "): " + q_name;
    }

    statusbar_->copy_label(label.c_str());
    statusbar_->redraw();
}

void MainWindow::rebuild_menu() {
    menubar_->clear();

    // File menu (placed to the left of Sort)
    menubar_->add("File/Open Directory...", FL_CTRL | 'o', menu_cb, menu_action_data(MenuAction::FILE_OPEN_DIR), 0);
    menubar_->add("File/Rescan and Retry", FL_F + 5, menu_cb, menu_action_data(MenuAction::FILE_RESCAN), 0);
    menubar_->add("File/Export as PDF...",  FL_CTRL | 'e', menu_cb, menu_action_data(MenuAction::FILE_EXPORT_PDF), 0);
    menubar_->add("File/Save Window Size",  0,             menu_cb, menu_action_data(MenuAction::FILE_SAVE_WIN_SIZE), FL_MENU_TOGGLE | (settings_.save_window_size ? FL_MENU_VALUE : 0));
    menubar_->add("File/Cache Info...",     0,             menu_cb, menu_action_data(MenuAction::FILE_CACHE_INFO), 0);
    menubar_->add("File/Garbage Collect Database", 0,      menu_cb, menu_action_data(MenuAction::FILE_GC_DB), 0);
    menubar_->add("File/Clear Tile Cache",  0,             menu_cb, menu_action_data(MenuAction::FILE_CLEAR_TILES), 0);
    menubar_->add("File/Tile Cache Limit/1 GB",      0,    menu_cb, menu_action_data(MenuAction::FILE_TILE_LIMIT_1G),        FL_MENU_RADIO | (settings_.tile_cache_max_mb == 1024 ? FL_MENU_VALUE : 0));
    menubar_->add("File/Tile Cache Limit/4 GB",      0,    menu_cb, menu_action_data(MenuAction::FILE_TILE_LIMIT_4G),        FL_MENU_RADIO | (settings_.tile_cache_max_mb == 4096 ? FL_MENU_VALUE : 0));
    menubar_->add("File/Tile Cache Limit/8 GB",      0,    menu_cb, menu_action_data(MenuAction::FILE_TILE_LIMIT_8G),        FL_MENU_RADIO | (settings_.tile_cache_max_mb == 8192 ? FL_MENU_VALUE : 0));
    menubar_->add("File/Tile Cache Limit/Unlimited", 0,    menu_cb, menu_action_data(MenuAction::FILE_TILE_LIMIT_UNLIMITED), FL_MENU_RADIO | (settings_.tile_cache_max_mb == 0    ? FL_MENU_VALUE : 0));
    menubar_->add("File/Exit",              FL_CTRL | 'q', menu_cb, menu_action_data(MenuAction::FILE_EXIT), 0);

    bool is_single = (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE);
    bool is_flat_treemap = (active_layout_ == LayoutEngine::LayoutType::TREEMAP);
    bool is_hier_treemap = (active_layout_ == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP);
    bool is_treemap = (is_flat_treemap || is_hier_treemap);
    int font_sz = info_panel_ ? info_panel_->get_font_size() : 14;

    if (is_single) {
        menubar_->add("View/Exit Viewer (Esc)", FL_Escape, menu_cb, menu_action_data(MenuAction::EXIT_VIEWER));
        menubar_->add("View/Save View Config",  0,         menu_cb, menu_action_data(MenuAction::VIEW_SAVE_CONFIG), 0);
        menubar_->add("View/Information Panel", 0, menu_cb, menu_action_data(MenuAction::TOGGLE_INFO_PANEL), FL_MENU_TOGGLE | (info_panel_visible_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Small (11pt)",   0, menu_cb, menu_action_data(MenuAction::INFO_FONT_11), FL_MENU_RADIO | (font_sz == 11 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Medium (14pt)",  0, menu_cb, menu_action_data(MenuAction::INFO_FONT_14), FL_MENU_RADIO | (font_sz == 14 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Large (18pt)",   0, menu_cb, menu_action_data(MenuAction::INFO_FONT_18), FL_MENU_RADIO | (font_sz == 18 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/X-Large (24pt)", 0, menu_cb, menu_action_data(MenuAction::INFO_FONT_24), FL_MENU_RADIO | (font_sz == 24 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Custom...",      0, menu_cb, menu_action_data(MenuAction::INFO_FONT_CUSTOM), 0);
        menubar_->add("View/Reset Directory Filter", FL_CTRL | 'r', menu_cb, menu_action_data(MenuAction::RESET_DIR_FILTER), 0);
        update_navigation();
        menubar_->redraw();
        return;
    }

    if (is_treemap) {
        int val_fs = (treemap_metric_ == LayoutEngine::TreemapMetric::FILE_SIZE) ? FL_MENU_VALUE : 0;
        int val_pa = (treemap_metric_ == LayoutEngine::TreemapMetric::PIXEL_AREA) ? FL_MENU_VALUE : 0;
        int val_dc = (treemap_metric_ == LayoutEngine::TreemapMetric::DUPLICATE_COUNT) ? FL_MENU_VALUE : 0;
        int val_eq = (treemap_metric_ == LayoutEngine::TreemapMetric::EQUAL_SIZE) ? FL_MENU_VALUE : 0;

        menubar_->add("Size tiles by/File Size",       0, menu_cb, menu_action_data(MenuAction::METRIC_FILE_SIZE), FL_MENU_RADIO | val_fs);
        menubar_->add("Size tiles by/Pixel Area",      0, menu_cb, menu_action_data(MenuAction::METRIC_PIXEL_AREA), FL_MENU_RADIO | val_pa);
        menubar_->add("Size tiles by/Duplicate Count", 0, menu_cb, menu_action_data(MenuAction::METRIC_DUP_COUNT), FL_MENU_RADIO | val_dc);
        menubar_->add("Size tiles by/Equal Size",      0, menu_cb, menu_action_data(MenuAction::METRIC_EQUAL_SIZE), FL_MENU_RADIO | val_eq);

        menubar_->add("View/Layout/Justified Grid",       FL_CTRL | '1', menu_cb, menu_action_data(MenuAction::LAYOUT_JUSTIFIED), FL_MENU_RADIO);
        menubar_->add("View/Layout/Flat Treemap",         FL_CTRL | '2', menu_cb, menu_action_data(MenuAction::LAYOUT_TREEMAP), FL_MENU_RADIO | (is_flat_treemap ? FL_MENU_VALUE : 0));
        menubar_->add("View/Layout/Hierarchical Treemap", FL_CTRL | '3', menu_cb, menu_action_data(MenuAction::LAYOUT_HIER_TREEMAP), FL_MENU_RADIO | (is_hier_treemap ? FL_MENU_VALUE : 0));
        menubar_->add("View/Save View Config",            0,             menu_cb, menu_action_data(MenuAction::VIEW_SAVE_CONFIG), 0);

        int val_at = (treemap_style_ == VirtualViewport::TreemapRenderStyle::ALL_THUMBNAILS) ? FL_MENU_VALUE : 0;
        int val_ct = (treemap_style_ == VirtualViewport::TreemapRenderStyle::CUSHION_TREEMAP) ? FL_MENU_VALUE : 0;
        int val_fc = (treemap_style_ == VirtualViewport::TreemapRenderStyle::FILE_TYPE_COLORS) ? FL_MENU_VALUE : 0;
        menubar_->add("View/Treemap Style/All Thumbnails",   0, menu_cb, menu_action_data(MenuAction::STYLE_ALL_THUMBS), FL_MENU_RADIO | val_at);
        menubar_->add("View/Treemap Style/Cushion Treemap",  0, menu_cb, menu_action_data(MenuAction::STYLE_CUSHION), FL_MENU_RADIO | val_ct);
        menubar_->add("View/Treemap Style/File Type Colors", 0, menu_cb, menu_action_data(MenuAction::STYLE_FILE_COLORS), FL_MENU_RADIO | val_fc);

        int th = static_cast<int>(std::round(hierarchy_thumbnail_threshold_));
        int val_th1  = (th <= 1)  ? FL_MENU_VALUE : 0;
        int val_th6  = (th == 6)  ? FL_MENU_VALUE : 0;
        int val_th8  = (th == 8)  ? FL_MENU_VALUE : 0;
        int val_th12 = (th == 12) ? FL_MENU_VALUE : 0;
        int val_th16 = (th == 16) ? FL_MENU_VALUE : 0;
        int val_th24 = (th == 24) ? FL_MENU_VALUE : 0;
        int val_th32 = (th == 32) ? FL_MENU_VALUE : 0;

        menubar_->add("View/Hierarchy Thumbnail Threshold/All Visible (Default)", 0, menu_cb, menu_action_data(MenuAction::THRESH_1), FL_MENU_RADIO | val_th1);
        menubar_->add("View/Hierarchy Thumbnail Threshold/Dense (6px)",           0, menu_cb, menu_action_data(MenuAction::THRESH_6), FL_MENU_RADIO | val_th6);
        menubar_->add("View/Hierarchy Thumbnail Threshold/Compact (8px)",         0, menu_cb, menu_action_data(MenuAction::THRESH_8), FL_MENU_RADIO | val_th8);
        menubar_->add("View/Hierarchy Thumbnail Threshold/Balanced (12px)",   0, menu_cb, menu_action_data(MenuAction::THRESH_12), FL_MENU_RADIO | val_th12);
        menubar_->add("View/Hierarchy Thumbnail Threshold/Coarse (16px)",     0, menu_cb, menu_action_data(MenuAction::THRESH_16), FL_MENU_RADIO | val_th16);
        menubar_->add("View/Hierarchy Thumbnail Threshold/Large (24px)",      0, menu_cb, menu_action_data(MenuAction::THRESH_24), FL_MENU_RADIO | val_th24);
        menubar_->add("View/Hierarchy Thumbnail Threshold/Very Large (32px)", 0, menu_cb, menu_action_data(MenuAction::THRESH_32), FL_MENU_RADIO | val_th32);
        menubar_->add("View/Hierarchy Thumbnail Threshold/Custom...",         0, menu_cb, menu_action_data(MenuAction::THRESH_CUSTOM), 0);

        menubar_->add("View/Deduplicate Copies in Flat Views", 0, menu_cb, menu_action_data(MenuAction::TOGGLE_DEDUP_FLAT), FL_MENU_TOGGLE | (deduplicate_flat_views_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Include Images Inside PDFs", 0, menu_cb, menu_action_data(MenuAction::TOGGLE_INCLUDE_PDFS), FL_MENU_TOGGLE | (include_pdfs_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Include Images Inside Office Docs", 0, menu_cb, menu_action_data(MenuAction::TOGGLE_INCLUDE_OFFICE), FL_MENU_TOGGLE | (include_office_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Include Images Inside Archives", 0, menu_cb, menu_action_data(MenuAction::TOGGLE_INCLUDE_ARCHIVES), FL_MENU_TOGGLE | (include_archives_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Information Panel", 0, menu_cb, menu_action_data(MenuAction::TOGGLE_INFO_PANEL), FL_MENU_TOGGLE | (info_panel_visible_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Small (11pt)",   0, menu_cb, menu_action_data(MenuAction::INFO_FONT_11), FL_MENU_RADIO | (font_sz == 11 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Medium (14pt)",  0, menu_cb, menu_action_data(MenuAction::INFO_FONT_14), FL_MENU_RADIO | (font_sz == 14 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Large (18pt)",   0, menu_cb, menu_action_data(MenuAction::INFO_FONT_18), FL_MENU_RADIO | (font_sz == 18 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/X-Large (24pt)", 0, menu_cb, menu_action_data(MenuAction::INFO_FONT_24), FL_MENU_RADIO | (font_sz == 24 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Custom...",      0, menu_cb, menu_action_data(MenuAction::INFO_FONT_CUSTOM), 0);
        menubar_->add("View/Reset Directory Filter", FL_CTRL | 'r', menu_cb, menu_action_data(MenuAction::RESET_DIR_FILTER), 0);
    } else {
        // Justified Grid mode
        int val_az  = (current_sort_criteria_ == ImageStore::SortCriteria::ALPHABETICAL    && sort_ascending_)  ? FL_MENU_VALUE : 0;
        int val_za  = (current_sort_criteria_ == ImageStore::SortCriteria::ALPHABETICAL    && !sort_ascending_) ? FL_MENU_VALUE : 0;
        int val_dcm = (current_sort_criteria_ == ImageStore::SortCriteria::DUPLICATE_COUNT && !sort_ascending_) ? FL_MENU_VALUE : 0;
        int val_dcf = (current_sort_criteria_ == ImageStore::SortCriteria::DUPLICATE_COUNT && sort_ascending_)  ? FL_MENU_VALUE : 0;
        int val_fss = (current_sort_criteria_ == ImageStore::SortCriteria::FILE_SIZE       && sort_ascending_)  ? FL_MENU_VALUE : 0;
        int val_fsl = (current_sort_criteria_ == ImageStore::SortCriteria::FILE_SIZE       && !sort_ascending_) ? FL_MENU_VALUE : 0;
        int val_pas = (current_sort_criteria_ == ImageStore::SortCriteria::PIXEL_AREA     && sort_ascending_)  ? FL_MENU_VALUE : 0;
        int val_pal = (current_sort_criteria_ == ImageStore::SortCriteria::PIXEL_AREA     && !sort_ascending_) ? FL_MENU_VALUE : 0;
        int val_ara = (current_sort_criteria_ == ImageStore::SortCriteria::ASPECT_RATIO   && sort_ascending_)  ? FL_MENU_VALUE : 0;
        int val_ard = (current_sort_criteria_ == ImageStore::SortCriteria::ASPECT_RATIO   && !sort_ascending_) ? FL_MENU_VALUE : 0;
        int val_do  = (current_sort_criteria_ == ImageStore::SortCriteria::TIMESTAMP      && sort_ascending_)  ? FL_MENU_VALUE : 0;
        int val_dn  = (current_sort_criteria_ == ImageStore::SortCriteria::TIMESTAMP      && !sort_ascending_) ? FL_MENU_VALUE : 0;
        int val_edo = (current_sort_criteria_ == ImageStore::SortCriteria::EXIF_DATE      && sort_ascending_)  ? FL_MENU_VALUE : 0;
        int val_edn = (current_sort_criteria_ == ImageStore::SortCriteria::EXIF_DATE      && !sort_ascending_) ? FL_MENU_VALUE : 0;
        int val_simf = (current_sort_criteria_ == ImageStore::SortCriteria::SIMILARITY_FAST)                    ? FL_MENU_VALUE : 0;
        int val_sima = (current_sort_criteria_ == ImageStore::SortCriteria::SIMILARITY_ACCURATE)                ? FL_MENU_VALUE : 0;

        int val_s256 = (sift_thumbnail_size_ == 256) ? FL_MENU_VALUE : 0;
        int val_s512 = (sift_thumbnail_size_ == 512) ? FL_MENU_VALUE : 0;

        menubar_->add("Sort/Alphabetical (A-Z)",            0, menu_cb, menu_action_data(MenuAction::SORT_ALPHA_ASC),  FL_MENU_RADIO | val_az);
        menubar_->add("Sort/Alphabetical (Z-A)",            0, menu_cb, menu_action_data(MenuAction::SORT_ALPHA_DESC), FL_MENU_RADIO | val_za);
        menubar_->add("Sort/Duplicate Count (Most First)",   0, menu_cb, menu_action_data(MenuAction::SORT_DUP_DESC),  FL_MENU_RADIO | val_dcm);
        menubar_->add("Sort/Duplicate Count (Fewest First)", 0, menu_cb, menu_action_data(MenuAction::SORT_DUP_ASC),   FL_MENU_RADIO | val_dcf);
        menubar_->add("Sort/File Size (Smallest)",          0, menu_cb, menu_action_data(MenuAction::SORT_SIZE_ASC),   FL_MENU_RADIO | val_fss);
        menubar_->add("Sort/File Size (Largest)",           0, menu_cb, menu_action_data(MenuAction::SORT_SIZE_DESC),  FL_MENU_RADIO | val_fsl);
        menubar_->add("Sort/Pixel Area (Smallest)",         0, menu_cb, menu_action_data(MenuAction::SORT_AREA_ASC),   FL_MENU_RADIO | val_pas);
        menubar_->add("Sort/Pixel Area (Largest)",          0, menu_cb, menu_action_data(MenuAction::SORT_AREA_DESC),  FL_MENU_RADIO | val_pal);
        menubar_->add("Sort/Aspect Ratio (Portrait First)",  0, menu_cb, menu_action_data(MenuAction::SORT_ASPECT_ASC), FL_MENU_RADIO | val_ara);
        menubar_->add("Sort/Aspect Ratio (Landscape First)", 0, menu_cb, menu_action_data(MenuAction::SORT_ASPECT_DESC),FL_MENU_RADIO | val_ard);
        menubar_->add("Sort/Date (Oldest)",                 0, menu_cb, menu_action_data(MenuAction::SORT_DATE_ASC),   FL_MENU_RADIO | val_do);
        menubar_->add("Sort/Date (Newest)",                 0, menu_cb, menu_action_data(MenuAction::SORT_DATE_DESC),  FL_MENU_RADIO | val_dn);
        menubar_->add("Sort/Date Taken (EXIF) (Oldest)",    0, menu_cb, menu_action_data(MenuAction::SORT_EXIF_DATE_ASC),  FL_MENU_RADIO | val_edo);
        menubar_->add("Sort/Date Taken (EXIF) (Newest)",    0, menu_cb, menu_action_data(MenuAction::SORT_EXIF_DATE_DESC), FL_MENU_RADIO | val_edn);
        menubar_->add("Sort/SIFT Similarity (Fast)",          0, menu_cb, menu_action_data(MenuAction::SORT_SIFT_FAST), FL_MENU_RADIO | val_simf);
        menubar_->add("Sort/SIFT Similarity (High Accuracy)", 0, menu_cb, menu_action_data(MenuAction::SORT_SIFT_ACCURATE), FL_MENU_RADIO | val_sima);
        menubar_->add("Sort/SIFT Resolution/Standard (256px)",   0, menu_cb, menu_action_data(MenuAction::SIFT_RES_256), FL_MENU_RADIO | val_s256);
        menubar_->add("Sort/SIFT Resolution/Fine Detail (512px)", 0, menu_cb, menu_action_data(MenuAction::SIFT_RES_512), FL_MENU_RADIO | val_s512);

        menubar_->add("View/Layout/Justified Grid",       FL_CTRL | '1', menu_cb, menu_action_data(MenuAction::LAYOUT_JUSTIFIED), FL_MENU_RADIO | FL_MENU_VALUE);
        menubar_->add("View/Layout/Flat Treemap",         FL_CTRL | '2', menu_cb, menu_action_data(MenuAction::LAYOUT_TREEMAP), FL_MENU_RADIO);
        menubar_->add("View/Layout/Hierarchical Treemap", FL_CTRL | '3', menu_cb, menu_action_data(MenuAction::LAYOUT_HIER_TREEMAP), FL_MENU_RADIO);
        menubar_->add("View/Save View Config",            0,             menu_cb, menu_action_data(MenuAction::VIEW_SAVE_CONFIG), 0);

        menubar_->add("View/Zoom In (Ctrl+Wheel Up)",    FL_CTRL | '=', menu_cb, menu_action_data(MenuAction::ZOOM_IN));
        menubar_->add("View/Zoom Out (Ctrl+Wheel Down)", FL_CTRL | '-', menu_cb, menu_action_data(MenuAction::ZOOM_OUT));
        menubar_->add("View/Reset Zoom",                 FL_CTRL | '0', menu_cb, menu_action_data(MenuAction::ZOOM_RESET));
        menubar_->add("View/Navigator (Minimap)",        0,             menu_cb, menu_action_data(MenuAction::TOGGLE_MINIMAP), FL_MENU_TOGGLE | (viewport_->show_minimap() ? FL_MENU_VALUE : 0));
        menubar_->add("View/Deduplicate Copies in Flat Views", 0,       menu_cb, menu_action_data(MenuAction::TOGGLE_DEDUP_FLAT), FL_MENU_TOGGLE | (deduplicate_flat_views_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Include Images Inside PDFs", 0,             menu_cb, menu_action_data(MenuAction::TOGGLE_INCLUDE_PDFS), FL_MENU_TOGGLE | (include_pdfs_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Include Images Inside Office Docs", 0,      menu_cb, menu_action_data(MenuAction::TOGGLE_INCLUDE_OFFICE), FL_MENU_TOGGLE | (include_office_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Include Images Inside Archives", 0,         menu_cb, menu_action_data(MenuAction::TOGGLE_INCLUDE_ARCHIVES), FL_MENU_TOGGLE | (include_archives_ ? FL_MENU_VALUE : 0));
        menubar_->add("View/Information Panel",          0,             menu_cb, menu_action_data(MenuAction::TOGGLE_INFO_PANEL), FL_MENU_TOGGLE | (info_panel_visible_ ? FL_MENU_VALUE : 0));

        menubar_->add("View/Info Panel Font Size/Small (11pt)",   0, menu_cb, menu_action_data(MenuAction::INFO_FONT_11), FL_MENU_RADIO | (font_sz == 11 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Medium (14pt)",  0, menu_cb, menu_action_data(MenuAction::INFO_FONT_14), FL_MENU_RADIO | (font_sz == 14 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Large (18pt)",   0, menu_cb, menu_action_data(MenuAction::INFO_FONT_18), FL_MENU_RADIO | (font_sz == 18 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/X-Large (24pt)", 0, menu_cb, menu_action_data(MenuAction::INFO_FONT_24), FL_MENU_RADIO | (font_sz == 24 ? FL_MENU_VALUE : 0));
        menubar_->add("View/Info Panel Font Size/Custom...",      0, menu_cb, menu_action_data(MenuAction::INFO_FONT_CUSTOM), 0);

        menubar_->add("View/Reset Directory Filter", FL_CTRL | 'r', menu_cb, menu_action_data(MenuAction::RESET_DIR_FILTER), 0);
    }

    update_navigation();
    menubar_->redraw();
}

// ── timer / event poll ────────────────────────────────────────────────────

void MainWindow::timer_cb(void* data) {
    MainWindow* win = static_cast<MainWindow*>(data);
    win->poll_events();
    Fl::repeat_timeout(0.016, timer_cb, data);
}

void MainWindow::poll_events() {
    poll_similarity();
    if (info_panel_) info_panel_->poll_exif_result();
    bool need_redraw = false;
    bool status_dirty = false;
    std::vector<size_t> changed;
    
    UpdateEvent ev;
    int process_count = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
    while (process_count < 2048 && std::chrono::steady_clock::now() < deadline && update_queue_.try_dequeue(ev)) {
        process_count++;
        if (ev.session != session_id_) continue;
        if (ev.job.has_image() && (!store_.contains(ev.job.image_id) ||
            store_.get(ev.job.image_id).revision != ev.job.revision)) continue;
        if (ev.job.request && ev.job.request != viewer_request_) continue;
        if (ev.type == UpdateEvent::Type::FILESYSTEM_CHANGED) {
            if (scanner_) scanner_->request_rescan();
        } else if (ev.type == UpdateEvent::Type::FILESYSTEM_RENAMED) {
            for (auto* filter : {&directory_filter_, &pre_viewer_filter_}) {
                if (!filter->empty() && path_is_within(*filter, ev.rename.old_filepath))
                    *filter = ev.rename.new_filepath + filter->substr(ev.rename.old_filepath.size());
            }
            layout_dirty_ = true;
            status_dirty = true;
            if (scanner_) scanner_->request_rename(ev.rename.old_filepath, ev.rename.new_filepath);
        } else if (ev.type == UpdateEvent::Type::WATCH_STATUS) {
            // Automatic watch retries must not keep interrupting image information.
            if (ev.message != watch_status_) {
                watch_status_ = ev.message;
                watch_status_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                status_dirty = true;
            }
        } else if (ev.type == UpdateEvent::Type::DATABASE_ERROR || ev.type == UpdateEvent::Type::SCAN_ERROR) {
            background_error_ = ev.message;
            status_dirty = true;
        } else if (ev.type == UpdateEvent::Type::IMAGE_DISCOVERED) {
            const size_t existing_id = store_.find_by_filepath(ev.image.filepath);
            const uint64_t prev_rev = store_.contains(existing_id) ? store_.get(existing_id).revision : 0;
            size_t idx = store_.add_image(ev.image.filepath, ev.image.aspect_ratio,
                                          ev.image.width, ev.image.height,
                                          ev.image.file_size, ev.image.file_timestamp,
                                          ev.image.content_hash, ev.image.stamp,
                                          ev.image.exif_timestamp);
            auto& entry = store_.get(idx);
            // Never downgrade best_quality on an existing entry whose revision didn't change.
            if (prev_rev == 0 || entry.revision != prev_rev ||
                static_cast<int>(ev.image.best_quality) > static_cast<int>(entry.best_quality)) {
                entry.best_quality = ev.image.best_quality;
            }
            if (open_single_image_on_start_ && explicit_files_.size() == 1) {
                open_single_image_on_start_ = false;
                enter_single_image_mode(idx, ev.image.filepath);
            } else if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                       viewport_->current_single_image() == idx && entry.revision != prev_rev) {
                enter_single_image_mode(idx, ev.image.filepath);
            }
            layout_dirty_ = true;
            status_dirty = true;
            
            if (entry.best_quality == ThumbQuality::NONE) {
                if (pending_db_build_.insert(idx).second) db_build_total_++;
                scheduler_.enqueue_background(idx);
            }
        } else if (ev.type == UpdateEvent::Type::SCAN_PROGRESS) {
            status_dirty = true;
        } else if (ev.type == UpdateEvent::Type::THUMB_READY) {
            store_.set_thumbnail(ev.thumb.image_index, ev.thumb.filepath, ev.thumb.quality,
                                 ev.thumb.jpeg_data.data(), ev.thumb.jpeg_data.size(),
                                 ev.thumb.width, ev.thumb.height);
            changed.push_back(ev.thumb.image_index);
            need_redraw = true;
            scheduler_.on_thumbnail_fulfilled(ev.thumb.image_index);
            if (pending_db_build_.erase(ev.thumb.image_index) > 0) {
                status_dirty = true;
            }
        } else if (ev.type == UpdateEvent::Type::THUMB_RGB_READY) {
            if (!store_.contains(ev.thumb_rgb.image_index)) continue;
            auto& entry = store_.get(ev.thumb_rgb.image_index);
            const bool hash_newly_known = entry.content_hash.empty() && !ev.thumb_rgb.content_hash.empty();
            if (hash_newly_known) {
                store_.set_content_hash(ev.thumb_rgb.image_index, ev.thumb_rgb.content_hash);
            }
            const bool dims_newly_known =
                (entry.original_width <= 0 || entry.original_height <= 0) &&
                ev.thumb_rgb.orig_width > 0 && ev.thumb_rgb.orig_height > 0;
            if (dims_newly_known) {
                entry.original_width = ev.thumb_rgb.orig_width;
                entry.original_height = ev.thumb_rgb.orig_height;
                entry.aspect_ratio = static_cast<double>(entry.original_width) / entry.original_height;
                if (active_layout_ == LayoutEngine::LayoutType::JUSTIFIED ||
                    treemap_metric_ == LayoutEngine::TreemapMetric::PIXEL_AREA) {
                    layout_dirty_ = true;
                }
            }
            if (ev.thumb_rgb.exif_timestamp > 0 && entry.exif_timestamp == 0) {
                entry.exif_timestamp = ev.thumb_rgb.exif_timestamp;
                if (current_sort_criteria_ == ImageStore::SortCriteria::EXIF_DATE) {
                    layout_dirty_ = true;
                }
            }
            if ((hash_newly_known || dims_newly_known) && current_selected_filepath_ == entry.filepath && info_panel_visible_) {
                info_panel_->display_info(entry, store_.get_filepaths_for_hash(entry.content_hash, entry.filepath));
            }
            store_.set_thumbnail_rgb(ev.thumb_rgb.image_index, ev.thumb_rgb.filepath,
                                     ev.thumb_rgb.quality, std::move(ev.thumb_rgb.rgb_data),
                                     ev.thumb_rgb.width, ev.thumb_rgb.height, ev.thumb_rgb.generation);
            changed.push_back(ev.thumb_rgb.image_index);
            need_redraw = true;
            scheduler_.on_thumbnail_fulfilled(ev.thumb_rgb.image_index);
            if (pending_db_build_.erase(ev.thumb_rgb.image_index) > 0) {
                status_dirty = true;
            }
            if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                viewport_->current_single_image() == ev.thumb_rgb.image_index) {
                status_dirty = true;
            }
        } else if (ev.type == UpdateEvent::Type::THUMB_FAILED) {
            store_.set_thumbnail(ev.failed.image_index, ev.failed.filepath, ThumbQuality::FAILED, nullptr, 0, 0, 0);
            if (!ev.message.empty()) { background_error_ = ev.message + "  (F5 to retry)"; status_dirty = true; }
            changed.push_back(ev.failed.image_index);
            need_redraw = true;
            scheduler_.on_thumbnail_fulfilled(ev.failed.image_index);
            if (pending_db_build_.erase(ev.failed.image_index) > 0) {
                status_dirty = true;
            }
        } else if (ev.type == UpdateEvent::Type::FULL_RES_READY) {
            if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                viewport_->current_single_image() == ev.full_res.image_index) {
                if (ev.full_res.rgb_data.empty() || ev.full_res.width <= 0 || ev.full_res.height <= 0) continue;
                if (ev.full_res.anim_frames.size() > 1) {
                    viewport_->set_animation_frames(std::move(ev.full_res.anim_frames),
                                                    std::move(ev.full_res.anim_delays_ms),
                                                    ev.full_res.width, ev.full_res.height);
                } else {
                    viewport_->set_full_res_image(std::move(ev.full_res.rgb_data), ev.full_res.width, ev.full_res.height);
                    std::string filename = std::filesystem::path(ev.full_res.filepath).filename().string();
                    std::string label = "  Viewing: " + filename;
                    statusbar_->copy_label(label.c_str());
                    statusbar_->redraw();
                }
            }
        } else if (ev.type == UpdateEvent::Type::FULL_RES_FAILED) {
            background_error_ = ev.message + "  (F5 to retry)";
            viewport_->set_load_error(background_error_);
            status_dirty = true;
        } else if (ev.type == UpdateEvent::Type::TILE_AVAILABLE) {
            need_redraw = true;
        } else if (ev.type == UpdateEvent::Type::TILES_READY) {
            if (store_.contains(ev.job.image_id)) {
                auto& entry = store_.get(ev.job.image_id);
                if (!ev.message.empty() && entry.content_hash.empty()) {
                    store_.set_content_hash(ev.job.image_id, ev.message);
                }
                if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                    viewport_->current_single_image() == ev.job.image_id) {
                    if (!ev.message.empty()) {
                        viewport_->set_tile_manager(tile_manager_, ev.message,
                                                    entry.original_width, entry.original_height);
                    }
                    viewport_->mark_full_res_ready();
                }
            }
            status_dirty = true;
        } else if (ev.type == UpdateEvent::Type::TILE_GENERATION_PROGRESS) {
            if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                viewport_->current_single_image() == ev.tile_progress.image_index) {
                std::string filename = std::filesystem::path(ev.tile_progress.filepath).filename().string();
                int percent = (ev.tile_progress.current_row * 100) / std::max(1, ev.tile_progress.total_rows);
                std::string label = "  Viewing: " + filename + "  [Generating Map: " + std::to_string(percent) + "%]";
                statusbar_->copy_label(label.c_str());
                statusbar_->redraw();
            }
        } else if (ev.type == UpdateEvent::Type::THUMB_GENERATION_PROGRESS) {
            if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                viewport_->current_single_image() == ev.thumb_progress.image_index) {
                std::string filename = std::filesystem::path(ev.thumb_progress.filepath).filename().string();
                std::string label = "  Viewing: " + filename + "  [Generating High-Res Overview: " + std::to_string(ev.thumb_progress.percent) + "%]";
                statusbar_->copy_label(label.c_str());
                statusbar_->redraw();
            }
        } else if (ev.type == UpdateEvent::Type::IMAGE_DELETED) {
            std::cout << "DELETED: " << ev.deletion.filepath << std::endl;
            const size_t removed_id = store_.find_by_filepath(ev.deletion.filepath);
            store_.remove_image(ev.deletion.filepath);
            pending_db_build_.erase(removed_id);
            scheduler_.remove(removed_id);
            if (viewport_->get_selected_image() == removed_id) {
                viewport_->set_selected_image(static_cast<size_t>(-1));
                current_selected_filepath_.clear();
                info_panel_->clear_info();
            }
            if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                viewport_->current_single_image() == removed_id) {
                exit_single_image_mode();
            }
            layout_dirty_ = true;
            status_dirty = true;
        } else if (ev.type == UpdateEvent::Type::IMAGE_RENAMED) {
            std::cout << "RENAMED: " << ev.rename.old_filepath
                      << " -> " << ev.rename.new_filepath << std::endl;
            const auto source_id = store_.find_by_filepath(ev.rename.old_filepath);
            const auto replaced_id = store_.find_by_filepath(ev.rename.new_filepath);
            const auto viewed_id = viewport_->current_single_image();
            const bool affected_viewer = viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE &&
                (viewed_id == source_id || viewed_id == replaced_id);
            store_.rename_image(ev.rename.old_filepath, ev.rename.new_filepath);
            pending_db_build_.erase(replaced_id);
            scheduler_.remove(replaced_id);
            if (current_selected_filepath_ == ev.rename.old_filepath || current_selected_filepath_ == ev.rename.new_filepath) {
                current_selected_filepath_ = ev.rename.new_filepath;
                viewport_->set_selected_image(source_id);
            }
            if (affected_viewer && store_.contains(source_id)) enter_single_image_mode(source_id, ev.rename.new_filepath);
            layout_dirty_ = true;
            status_dirty = true;
        } else if (ev.type == UpdateEvent::Type::SCAN_COMPLETE) {
            const bool first_complete = !scan_complete_;
            scan_complete_ = true;
            if (first_complete || ev.scan_complete.changed) {
                std::cout << "Scan complete." << std::endl;
                status_dirty = true;
                if (store_.size() > 0 &&
                    current_sort_criteria_ != ImageStore::SortCriteria::SIMILARITY_FAST &&
                    current_sort_criteria_ != ImageStore::SortCriteria::SIMILARITY_ACCURATE) {
                    store_.sort_entries(current_sort_criteria_, sort_ascending_);
                    layout_dirty_ = true;
                }
            }
        } else if (ev.type == UpdateEvent::Type::GC_PROGRESS) {
            std::string msg = "  Garbage Collecting: Checked " + std::to_string(ev.gc.checked) +
                              " / " + std::to_string(ev.gc.total) +
                              " (" + std::to_string(ev.gc.pruned) + " pruned)...";
            statusbar_->copy_label(msg.c_str());
            statusbar_->redraw();
        } else if (ev.type == UpdateEvent::Type::GC_COMPLETE) {
            gc_running_ = false;
            if (gc_thread_.joinable()) {
                gc_thread_.join();
            }
            if (ev.gc.pruned < 0) {
                background_error_ = "Cache cleanup failed. Check permissions and free disk space, then retry.";
                update_statusbar();
                continue;
            }
            std::string msg = "  Garbage Collection Complete: Checked " + std::to_string(ev.gc.checked) +
                              ", pruned " + std::to_string(ev.gc.pruned) + " stale entries.";
            statusbar_->copy_label(msg.c_str());
            statusbar_->redraw();
        }
    }

    // Admission control leaves excess background work as catalog IDs, not jobs holding buffers.
    scheduler_.admit_background(store_, pipeline_, scan_complete_, 16);
    if (watch_status_until_ != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() >= watch_status_until_) {
        watch_status_until_ = {};
        status_dirty = true;
    }
    if (status_dirty) {
        update_statusbar();
    }

    if (layout_dirty_) {
        auto now = std::chrono::steady_clock::now();
        auto elapsed_scan = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_layout_recompute_time_).count();
        auto elapsed_resize = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_resize_time_).count();
        
        bool resizing = reprioritize_pending_ && elapsed_resize < 100;
        bool scanning = !scan_complete_ && elapsed_scan < 200;
        
        if (!resizing && !scanning) {
            last_layout_recompute_time_ = now;
            recompute_layout(true);
        }
    } else if (need_redraw) {
        if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
            viewport_->redraw();
        } else {
            viewport_->apply_updates(changed);
        }
    }

    if (reprioritize_pending_) {
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_resize_time_).count();
        if (elapsed >= 100) {
            reprioritize_pending_ = false;
            if (viewport_->current_mode() == VirtualViewport::ViewMode::GRID) {
                if (layout_dirty_) {
                    recompute_layout(true);
                } else {
                    reprioritize_thumbnails();
                }
            }
        }
    }
}

void MainWindow::set_layout_mode(LayoutEngine::LayoutType type) {
    if (active_layout_ == type) return;
    active_layout_ = type;
    scheduler_.invalidate_view(pipeline_);
    zoom_anchor_.invalidate();
    layout_dirty_ = true;
    viewport_->set_scroll_offset(0);
    scrollbar_->value(0);

    rebuild_menu();
    resize(x(), y(), w(), h());
    recompute_layout(true);
}

void MainWindow::set_treemap_metric(LayoutEngine::TreemapMetric metric) {
    if (treemap_metric_ == metric) return;
    treemap_metric_ = metric;
    if (active_layout_ == LayoutEngine::LayoutType::TREEMAP || active_layout_ == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        scheduler_.invalidate_view(pipeline_);
        layout_dirty_ = true;
        rebuild_menu();
        recompute_layout(true);
    }
}

void MainWindow::set_treemap_style(VirtualViewport::TreemapRenderStyle style) {
    if (treemap_style_ == style) return;
    treemap_style_ = style;
    scheduler_.invalidate_view(pipeline_);
    viewport_->set_treemap_render_style(style);
    rebuild_menu();
    resize(x(), y(), w(), h());
    if (active_layout_ == LayoutEngine::LayoutType::TREEMAP || active_layout_ == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        reprioritize_thumbnails();
    }
}

void MainWindow::recompute_layout(bool reprioritize) {
    const bool is_flat = (active_layout_ == LayoutEngine::LayoutType::JUSTIFIED ||
                          active_layout_ == LayoutEngine::LayoutType::TREEMAP);

    if (active_filter_.duplicates_only) {
        store_.ensure_duplicate_counts();
    }

    if (active_layout_ == LayoutEngine::LayoutType::TREEMAP) {
        if (treemap_metric_ == LayoutEngine::TreemapMetric::DUPLICATE_COUNT) {
            store_.ensure_duplicate_counts();
        }
        auto flat_items = store_.get_filtered_aspects(directory_filter_, deduplicate_flat_views_, &active_filter_);
        std::vector<TreemapItem> items;
        items.reserve(flat_items.size());
        for (const auto& [raw_idx, ar] : flat_items) {
            const auto& entry = store_.get(raw_idx);
            items.push_back(TreemapItem{raw_idx, view_config::compute_treemap_weight(entry, treemap_metric_), ar});
        }

        layout_result_ = layout_engine_.compute_treemap(items, viewport_->w(), viewport_->h(), 2.0);
        viewport_->set_layout(&layout_result_);
        viewport_->set_scroll_offset(0);
        scrollbar_->value(0, viewport_->h(), 0, viewport_->h());
    } else if (active_layout_ == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        if (treemap_metric_ == LayoutEngine::TreemapMetric::DUPLICATE_COUNT) {
            store_.ensure_duplicate_counts();
        }
        auto indexed = store_.get_filtered_aspects(directory_filter_, false, &active_filter_);
        std::vector<HierarchicalTreemapItem> items;
        items.reserve(indexed.size());
        for (const auto& [raw_idx, ar] : indexed) {
            const auto& entry = store_.get(raw_idx);
            std::string layout_path = entry.filepath;
            const auto vp = parse_virtual_image_path(entry.filepath);
            if (vp.is_virtual && (vp.kind == ContainerKind::OfficeZip || vp.kind == ContainerKind::LegacyDoc)) {
                layout_path = vp.container_path + "/" + std::filesystem::path(vp.member_path).filename().string();
            }
            items.push_back(HierarchicalTreemapItem{
                raw_idx, std::move(layout_path), view_config::compute_treemap_weight(entry, treemap_metric_), ar});
        }

        layout_result_ = layout_engine_.compute_hierarchical_treemap(
            items, directory_, directory_filter_, viewport_->w(), viewport_->h(), 1.5
        );
        viewport_->set_layout(&layout_result_);
        viewport_->set_scroll_offset(0);
        scrollbar_->value(0, viewport_->h(), 0, viewport_->h());
    } else {
        auto flat_items = store_.get_filtered_aspects(directory_filter_, is_flat && deduplicate_flat_views_, &active_filter_);
        layout_result_ = layout_engine_.compute_justified(flat_items, viewport_->content_width(), target_height_);
        viewport_->set_layout(&layout_result_);
        
        int max_scroll = std::max(0, static_cast<int>(layout_result_.total_height) - viewport_->h());
        int current_scroll = zoom_anchor_.resolve_scroll(layout_result_, viewport_->scroll_offset(), max_scroll);
        
        viewport_->set_scroll_offset(current_scroll);
        scrollbar_->value(current_scroll, viewport_->h(), 0, layout_result_.total_height);
    }
    
    layout_dirty_ = false;
    viewport_->redraw();
    update_statusbar();
    
    if (reprioritize && viewport_->current_mode() == VirtualViewport::ViewMode::GRID) {
        reprioritize_thumbnails();
    }
}

void MainWindow::capture_zoom_anchor(int vx, int vy, bool from_cursor) {
    if (active_layout_ != LayoutEngine::LayoutType::JUSTIFIED) {
        zoom_anchor_.invalidate();
        return;
    }
    zoom_anchor_.capture(layout_result_, viewport_->w(), viewport_->h(),
                         viewport_->scroll_offset(), viewport_->get_selected_image(),
                         vx, vy, from_cursor);
}

void MainWindow::reprioritize_thumbnails() {
    if (viewport_->current_mode() != VirtualViewport::ViewMode::GRID) return;

    ThumbnailScheduler::ViewState state;
    state.layout = active_layout_;
    state.treemap_metric = treemap_metric_;
    state.treemap_style = treemap_style_;
    state.directory_filter = directory_filter_;
    state.target_height = target_height_;
    state.hierarchy_thumbnail_threshold = hierarchy_thumbnail_threshold_;
    state.viewport_w = viewport_->w();
    state.viewport_h = viewport_->h();
    state.scan_complete = scan_complete_;

    auto visible_indices = viewport_->get_visible_indices();
    std::vector<LayoutEngine::LayoutResult::Box> visible_boxes;
    std::vector<LayoutEngine::LayoutResult::Box> prefetch_boxes;
    if (active_layout_ == LayoutEngine::LayoutType::JUSTIFIED) {
        visible_boxes = viewport_->get_visible_boxes(0);
        prefetch_boxes = viewport_->get_visible_boxes(viewport_->h() * 2);
    }

    if (scheduler_.reprioritize(store_, pipeline_, state, layout_result_,
                                visible_indices, visible_boxes, prefetch_boxes)) {
        reprioritize_pending_ = true;
        last_resize_time_ = std::chrono::steady_clock::now();
    }
}

// ── draw & resize & hide ───────────────────────────────────────────────────

void MainWindow::hide() {
    if (sift_running_) {
        sift_stop_requested_ = true;
    }
    if (gc_running_) {
        gc_stop_requested_ = true;
    }
    if (settings_.save_window_size) {
        settings_.window_width = w();
        settings_.window_height = h();
        if (x() >= 0 && y() >= 0) {
            settings_.window_x = x();
            settings_.window_y = y();
        }
        settings_.save();
    }
    Fl_Double_Window::hide();
}

void MainWindow::draw() {
    fl_color(color());
    fl_rectf(0, 0, w(), h());
    draw_children();

    if (info_panel_visible_ && info_panel_->visible()) {
        int split_x = info_panel_->x();
        int top_y = TOP_H;
        int bot_y = h() - STATUS_H;
        fl_color(fl_rgb_color(24, 24, 24));
        fl_line(split_x - 1, top_y, split_x - 1, bot_y);
        fl_color(fl_rgb_color(60, 60, 60));
        fl_line(split_x, top_y, split_x, bot_y);
    }
}

void MainWindow::resize(int X, int Y, int W, int H) {
    bool is_a_resize = (W != w() || H != h());

    if (settings_.save_window_size) {
        settings_.window_width = W;
        settings_.window_height = H;
        if (X >= 0 && Y >= 0) {
            settings_.window_x = X;
            settings_.window_y = Y;
        }
    }

    Fl_Double_Window::resize(X, Y, W, H);
    int vp_h = H - TOP_H - STATUS_H;

    int info_w = std::clamp(info_panel_width_, 160, std::max(160, W - 200));
    int vp_w = W;
    if (info_panel_visible_) {
        vp_w -= info_w;
    }

    menubar_->resize(0, 0, W, MENU_H);
    toolbar_background_->resize(0, MENU_H, W, TOP_H - MENU_H);
    const int search_w = std::clamp(W / 6, 110, 200);
    const int fmt_w = 108;
    const int lay_w = 150;
    const int retry_w = 86;
    const int retry_x = W - retry_w - 6;
    const int lay_x = retry_x - lay_w - 6;
    const int fmt_x = lay_x - fmt_w - 52; // room for "Layout:" label
    const int clr_x = fmt_x - 26;
    const int search_x = clr_x - search_w - 2;
    const int crumb_w = std::max(40, search_x - 48 - 6);
    breadcrumbs_->resize(48, MENU_H + 5, crumb_w, 26);
    search_input_->resize(search_x, MENU_H + 5, search_w, 26);
    clear_filter_button_->resize(clr_x, MENU_H + 5, 22, 26);
    format_filter_choice_->resize(fmt_x, MENU_H + 5, fmt_w, 26);
    layout_choice_->resize(lay_x, MENU_H + 5, lay_w, 26);
    retry_button_->resize(retry_x, MENU_H + 5, retry_w, 26);

    bool is_treemap = (active_layout_ == LayoutEngine::LayoutType::TREEMAP || active_layout_ == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP);
    bool show_legend = (viewport_->current_mode() == VirtualViewport::ViewMode::GRID &&
                        is_treemap &&
                        (treemap_style_ == VirtualViewport::TreemapRenderStyle::CUSHION_TREEMAP ||
                         treemap_style_ == VirtualViewport::TreemapRenderStyle::FILE_TYPE_COLORS));
    int legend_w = std::min(450, std::max(200, W - 200));

    if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
        viewport_->resize(0, TOP_H, vp_w, vp_h);
        scrollbar_->hide();
        legend_widget_->hide();
        statusbar_->resize(0, TOP_H + vp_h, W - 280, STATUS_H);
        statusbar_hint_->resize(W - 280, TOP_H + vp_h, 280, STATUS_H);
        statusbar_hint_->show();
    } else if (show_legend) {
        viewport_->resize(0, TOP_H, vp_w, vp_h);
        scrollbar_->hide();
        statusbar_hint_->hide();
        statusbar_->resize(0, TOP_H + vp_h, std::max(10, W - legend_w), STATUS_H);
        legend_widget_->resize(W - legend_w, TOP_H + vp_h, legend_w, STATUS_H);
        legend_widget_->show();
    } else if (is_treemap) {
        viewport_->resize(0, TOP_H, vp_w, vp_h);
        scrollbar_->hide();
        statusbar_hint_->hide();
        legend_widget_->hide();
        statusbar_->resize(0, TOP_H + vp_h, W, STATUS_H);
    } else {
        int content_w = std::max(vp_w - SCROLL_W, 10);
        viewport_->resize(0, TOP_H, content_w, vp_h);
        scrollbar_->resize(content_w, TOP_H, SCROLL_W, vp_h);
        scrollbar_->show();
        statusbar_hint_->hide();
        legend_widget_->hide();
        statusbar_->resize(0, TOP_H + vp_h, W, STATUS_H);
    }

    if (info_panel_visible_) {
        info_panel_->resize(vp_w, TOP_H, info_w, vp_h);
        info_panel_->show();
    } else {
        info_panel_->hide();
    }
    
    init_sizes();

    if (is_a_resize) {
        damage(FL_DAMAGE_ALL);
        viewport_->damage(FL_DAMAGE_ALL);
        menubar_->damage(FL_DAMAGE_ALL);
        statusbar_->damage(FL_DAMAGE_ALL);
        legend_widget_->damage(FL_DAMAGE_ALL);
    }

    if (viewport_->current_mode() == VirtualViewport::ViewMode::GRID) {
        reprioritize_pending_ = true;
        last_resize_time_ = std::chrono::steady_clock::now();
        layout_dirty_ = true;
    } else {
        layout_dirty_ = true;
    }
}

// ── callbacks ──────────────────────────────────────────────────────────────

void MainWindow::scroll_cb(Fl_Widget* w, void* data) {
    MainWindow* win = static_cast<MainWindow*>(data);
    win->viewport_->set_scroll_offset(win->scrollbar_->value());
    if (win->viewport_->current_mode() == VirtualViewport::ViewMode::GRID) {
        win->reprioritize_thumbnails();
    }
}

void MainWindow::menu_cb(Fl_Widget* w, void* data) {
    MainWindow* win = static_cast<MainWindow*>(w->window());
    if (!win) return;

    const MenuAction action = static_cast<MenuAction>(reinterpret_cast<uintptr_t>(data));
    bool apply_sort = false;
    ImageStore::SortCriteria criteria = ImageStore::SortCriteria::ALPHABETICAL;
    bool ascending = true;

    switch (action) {
        case MenuAction::SORT_ALPHA_ASC:  criteria = ImageStore::SortCriteria::ALPHABETICAL;    ascending = true;  apply_sort = true; break;
        case MenuAction::SORT_ALPHA_DESC: criteria = ImageStore::SortCriteria::ALPHABETICAL;    ascending = false; apply_sort = true; break;
        case MenuAction::SORT_SIZE_ASC:   criteria = ImageStore::SortCriteria::FILE_SIZE;       ascending = true;  apply_sort = true; break;
        case MenuAction::SORT_SIZE_DESC:  criteria = ImageStore::SortCriteria::FILE_SIZE;       ascending = false; apply_sort = true; break;
        case MenuAction::SORT_DATE_ASC:      criteria = ImageStore::SortCriteria::TIMESTAMP;       ascending = true;  apply_sort = true; break;
        case MenuAction::SORT_DATE_DESC:     criteria = ImageStore::SortCriteria::TIMESTAMP;       ascending = false; apply_sort = true; break;
        case MenuAction::SORT_EXIF_DATE_ASC: criteria = ImageStore::SortCriteria::EXIF_DATE;       ascending = true;  apply_sort = true; break;
        case MenuAction::SORT_EXIF_DATE_DESC:criteria = ImageStore::SortCriteria::EXIF_DATE;       ascending = false; apply_sort = true; break;
        case MenuAction::SORT_AREA_ASC:   criteria = ImageStore::SortCriteria::PIXEL_AREA;      ascending = true;  apply_sort = true; break;
        case MenuAction::SORT_AREA_DESC:  criteria = ImageStore::SortCriteria::PIXEL_AREA;      ascending = false; apply_sort = true; break;
        case MenuAction::SORT_ASPECT_ASC: criteria = ImageStore::SortCriteria::ASPECT_RATIO;    ascending = true;  apply_sort = true; break;
        case MenuAction::SORT_ASPECT_DESC:criteria = ImageStore::SortCriteria::ASPECT_RATIO;    ascending = false; apply_sort = true; break;
        case MenuAction::SORT_DUP_DESC:   criteria = ImageStore::SortCriteria::DUPLICATE_COUNT; ascending = false; apply_sort = true; break;
        case MenuAction::SORT_DUP_ASC:    criteria = ImageStore::SortCriteria::DUPLICATE_COUNT; ascending = true;  apply_sort = true; break;
        case MenuAction::LAYOUT_JUSTIFIED:    win->set_layout_mode(LayoutEngine::LayoutType::JUSTIFIED); break;
        case MenuAction::LAYOUT_TREEMAP:      win->set_layout_mode(LayoutEngine::LayoutType::TREEMAP); break;
        case MenuAction::LAYOUT_HIER_TREEMAP: win->set_layout_mode(LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP); break;
        case MenuAction::METRIC_FILE_SIZE:    win->set_treemap_metric(LayoutEngine::TreemapMetric::FILE_SIZE); break;
        case MenuAction::METRIC_PIXEL_AREA:   win->set_treemap_metric(LayoutEngine::TreemapMetric::PIXEL_AREA); break;
        case MenuAction::METRIC_DUP_COUNT:    win->set_treemap_metric(LayoutEngine::TreemapMetric::DUPLICATE_COUNT); break;
        case MenuAction::METRIC_EQUAL_SIZE:   win->set_treemap_metric(LayoutEngine::TreemapMetric::EQUAL_SIZE); break;
        case MenuAction::STYLE_FILE_COLORS:   win->set_treemap_style(VirtualViewport::TreemapRenderStyle::FILE_TYPE_COLORS); break;
        case MenuAction::STYLE_ALL_THUMBS:    win->set_treemap_style(VirtualViewport::TreemapRenderStyle::ALL_THUMBNAILS); break;
        case MenuAction::STYLE_CUSHION:       win->set_treemap_style(VirtualViewport::TreemapRenderStyle::CUSHION_TREEMAP); break;
        case MenuAction::ZOOM_IN:
            win->capture_zoom_anchor(win->viewport_->w() / 2, win->viewport_->h() / 2, false);
            win->target_height_ = std::min(win->target_height_ * 1.2, 800.0);
            win->recompute_layout(true);
            break;
        case MenuAction::ZOOM_OUT:
            win->capture_zoom_anchor(win->viewport_->w() / 2, win->viewport_->h() / 2, false);
            win->target_height_ = std::max(win->target_height_ / 1.2,  50.0);
            win->recompute_layout(true);
            break;
        case MenuAction::ZOOM_RESET:
            win->capture_zoom_anchor(win->viewport_->w() / 2, win->viewport_->h() / 2, false);
            win->target_height_ = 150.0;
            win->recompute_layout(true);
            break;
        case MenuAction::TOGGLE_INFO_PANEL:
            win->toggle_info_panel();
            break;
        case MenuAction::INFO_FONT_11: win->info_panel_->set_font_size(11); win->rebuild_menu(); break;
        case MenuAction::INFO_FONT_14: win->info_panel_->set_font_size(14); win->rebuild_menu(); break;
        case MenuAction::INFO_FONT_18: win->info_panel_->set_font_size(18); win->rebuild_menu(); break;
        case MenuAction::INFO_FONT_24: win->info_panel_->set_font_size(24); win->rebuild_menu(); break;
        case MenuAction::INFO_FONT_CUSTOM: {
            const char* val = fl_input("Enter font size (8\u201348):", "14");
            if (val) {
                int sz = std::atoi(val);
                if (sz >= 8 && sz <= 48) {
                    win->info_panel_->set_font_size(sz);
                    win->rebuild_menu();
                } else {
                    fl_alert("Please enter a size between 8 and 48.");
                }
            }
            break;
        }
        case MenuAction::RESET_DIR_FILTER: win->reset_directory_filter(); break;
        case MenuAction::TOGGLE_MINIMAP: {
            bool enabled = !win->viewport_->show_minimap();
            win->viewport_->set_show_minimap(enabled);
            win->rebuild_menu();
            break;
        }
        case MenuAction::EXIT_VIEWER:
            win->exit_single_image_mode();
            return;
        case MenuAction::TOGGLE_DEDUP_FLAT: {
            win->deduplicate_flat_views_ = !win->deduplicate_flat_views_;
            win->scheduler_.invalidate_view(win->pipeline_);
            win->layout_dirty_ = true;
            win->rebuild_menu();
            win->recompute_layout(true);
            break;
        }
        case MenuAction::TOGGLE_INCLUDE_PDFS:
            win->set_include_pdfs(!win->include_pdfs_);
            return;
        case MenuAction::TOGGLE_INCLUDE_OFFICE:
            win->set_include_office(!win->include_office_);
            return;
        case MenuAction::TOGGLE_INCLUDE_ARCHIVES:
            win->set_include_archives(!win->include_archives_);
            return;
        case MenuAction::FILE_OPEN_DIR:
            win->open_directory_dialog();
            return;
        case MenuAction::FILE_RESCAN:
            win->rescan_and_retry();
            return;
        case MenuAction::FILE_EXPORT_PDF:
            win->open_pdf_export_dialog();
            return;
        case MenuAction::VIEW_SAVE_CONFIG:
            win->save_view_config();
            return;
        case MenuAction::FILE_SAVE_WIN_SIZE:
            win->settings_.save_window_size = !win->settings_.save_window_size;
            if (win->settings_.save_window_size) {
                win->settings_.window_width = win->w();
                win->settings_.window_height = win->h();
                if (win->x() >= 0 && win->y() >= 0) {
                    win->settings_.window_x = win->x();
                    win->settings_.window_y = win->y();
                }
            }
            win->settings_.save();
            win->rebuild_menu();
            return;
        case MenuAction::FILE_GC_DB:
            win->start_garbage_collection();
            return;
        case MenuAction::FILE_CACHE_INFO:
            win->show_cache_info_dialog();
            return;
        case MenuAction::FILE_CLEAR_TILES:
            win->clear_tile_cache();
            return;
        case MenuAction::FILE_TILE_LIMIT_1G:
            win->set_tile_cache_limit_mb(1024);
            return;
        case MenuAction::FILE_TILE_LIMIT_4G:
            win->set_tile_cache_limit_mb(4096);
            return;
        case MenuAction::FILE_TILE_LIMIT_8G:
            win->set_tile_cache_limit_mb(8192);
            return;
        case MenuAction::FILE_TILE_LIMIT_UNLIMITED:
            win->set_tile_cache_limit_mb(0);
            return;
        case MenuAction::FILE_EXIT:
            win->hide();
            return;
        case MenuAction::THRESH_1:  win->set_hierarchy_thumbnail_threshold(1.0); break;
        case MenuAction::THRESH_6:  win->set_hierarchy_thumbnail_threshold(6.0); break;
        case MenuAction::THRESH_8:  win->set_hierarchy_thumbnail_threshold(8.0); break;
        case MenuAction::THRESH_12: win->set_hierarchy_thumbnail_threshold(12.0); break;
        case MenuAction::THRESH_16: win->set_hierarchy_thumbnail_threshold(16.0); break;
        case MenuAction::THRESH_24: win->set_hierarchy_thumbnail_threshold(24.0); break;
        case MenuAction::THRESH_32: win->set_hierarchy_thumbnail_threshold(32.0); break;
        case MenuAction::THRESH_CUSTOM: {
            std::string def_val = std::to_string((int)std::round(win->hierarchy_thumbnail_threshold_));
            const char* val = fl_input("Enter minimum thumbnail threshold in pixels (1\u2013128):", def_val.c_str());
            if (val) {
                double th = std::atof(val);
                if (th >= 1.0 && th <= 128.0) {
                    win->set_hierarchy_thumbnail_threshold(th);
                } else {
                    fl_alert("Please enter a threshold value between 1 and 128 pixels.");
                }
            }
            break;
        }
        case MenuAction::SORT_SIFT_FAST: {
            std::string q = win->current_selected_filepath_;
            if (q.empty() && win->store_.size() > 0) q = win->store_.at_position(0).filepath;
            if (!q.empty()) win->sort_by_sift_similarity(q, false);
            return;
        }
        case MenuAction::SORT_SIFT_ACCURATE: {
            std::string q = win->current_selected_filepath_;
            if (q.empty() && win->store_.size() > 0) q = win->store_.at_position(0).filepath;
            if (!q.empty()) win->sort_by_sift_similarity(q, true);
            return;
        }
        case MenuAction::SIFT_RES_256:
            win->sift_thumbnail_size_ = 256;
            win->rebuild_menu();
            return;
        case MenuAction::SIFT_RES_512:
            win->sift_thumbnail_size_ = 512;
            win->rebuild_menu();
            return;
        case MenuAction::NONE:
        default:
            return;
    }

    if (apply_sort) {
        win->current_sort_criteria_ = criteria;
        win->sort_ascending_ = ascending;
        win->cancel_similarity();
        win->store_.sort_entries(criteria, ascending);
        win->zoom_anchor_.invalidate();
        win->layout_dirty_ = true;
        win->viewport_->set_scroll_offset(0);
        win->recompute_layout(true);
        win->rebuild_menu();
        win->update_statusbar();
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

int MainWindow::handle(int event) {
    int split_x = info_panel_->x();
    int ey = Fl::event_y();
    int ex = Fl::event_x();
    bool in_split_zone = (info_panel_visible_ && ey >= TOP_H && ey <= h() - STATUS_H && std::abs(ex - split_x) <= 4);

    if (dragging_h_splitter_) {
        if (event == FL_DRAG) {
            int delta = drag_start_x_ - ex;
            int new_w = std::clamp(drag_start_info_w_ + delta, 160, std::max(160, w() - 250));
            if (new_w != info_panel_width_) {
                info_panel_width_ = new_w;
                resize(x(), y(), w(), h());
            }
            fl_cursor(FL_CURSOR_WE);
            return 1;
        } else if (event == FL_RELEASE) {
            dragging_h_splitter_ = false;
            if (!in_split_zone) {
                in_splitter_hover_ = false;
                fl_cursor(FL_CURSOR_DEFAULT);
            }
            return 1;
        }
        return 1;
    }

    if (event == FL_MOVE) {
        if (in_split_zone) {
            if (!in_splitter_hover_) {
                in_splitter_hover_ = true;
                fl_cursor(FL_CURSOR_WE);
            }
            return 1;
        } else if (in_splitter_hover_) {
            in_splitter_hover_ = false;
            fl_cursor(FL_CURSOR_DEFAULT);
        }
    } else if (event == FL_LEAVE) {
        if (in_splitter_hover_) {
            in_splitter_hover_ = false;
            fl_cursor(FL_CURSOR_DEFAULT);
        }
    } else if (event == FL_PUSH) {
        if (in_split_zone && Fl::event_button() == FL_LEFT_MOUSE) {
            if (Fl::event_clicks() > 0) {
                // Double-click resets width to default (280px)
                info_panel_width_ = 280;
                resize(x(), y(), w(), h());
                return 1;
            }
            dragging_h_splitter_ = true;
            drag_start_x_ = ex;
            drag_start_info_w_ = info_panel_width_;
            fl_cursor(FL_CURSOR_WE);
            return 1;
        }
    }

    if (event == FL_SHORTCUT && (Fl::event_state() & FL_CTRL) &&
        (Fl::event_key() == 'f' || Fl::event_key() == 'F')) {
        if (search_input_) {
            search_input_->take_focus();
#if defined(FL_API_VERSION) && FL_API_VERSION >= 10400
            search_input_->insert_position(0, search_input_->size());
#else
            search_input_->position(0, search_input_->size());
#endif
            return 1;
        }
    }

    if (event == FL_KEYDOWN && Fl::event_key() == FL_Escape) {
        handle_escape();
        return 1;
    }

    if (event == FL_MOUSEWHEEL) {
        if (!scrollbar_->visible()) {
            return Fl_Double_Window::handle(event);
        }
        int dy = Fl::event_dy();
        if (Fl::event_state() & FL_CTRL) {
            if (dy != 0) {
                int vx = Fl::event_x() - viewport_->x();
                int vy = Fl::event_y() - viewport_->y();
                capture_zoom_anchor(vx, vy, true);
                if (dy > 0) {
                    target_height_ = std::max(target_height_ / 1.2, 50.0);
                } else if (dy < 0) {
                    target_height_ = std::min(target_height_ * 1.2, 800.0);
                }
                recompute_layout(false);
                reprioritize_pending_ = true;
                last_resize_time_ = std::chrono::steady_clock::now();
            }
            return 1;
        } else {
            int new_val = scrollbar_->value() + dy * 50;
            if (new_val < 0) new_val = 0;
            // scrollbar_->maximum() is already total_height - viewport_h;
            // do NOT subtract viewport_->h() again or the bound goes negative.
            if (new_val > scrollbar_->maximum())
                new_val = scrollbar_->maximum();
            if (new_val < 0) new_val = 0;
            scrollbar_->value(new_val);
            scroll_cb(scrollbar_, this);
            return 1;
        }
    }
    return Fl_Double_Window::handle(event);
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

void MainWindow::save_view_config() {
    if (active_layout_ == LayoutEngine::LayoutType::JUSTIFIED) {
        settings_.default_layout = "justified";
    } else if (active_layout_ == LayoutEngine::LayoutType::TREEMAP) {
        settings_.default_layout = "treemap";
    } else {
        settings_.default_layout = "hierarchical-treemap";
    }

    if (treemap_metric_ == LayoutEngine::TreemapMetric::PIXEL_AREA) {
        settings_.default_treemap_metric = "pixel-area";
    } else if (treemap_metric_ == LayoutEngine::TreemapMetric::DUPLICATE_COUNT) {
        settings_.default_treemap_metric = "duplicate-count";
    } else if (treemap_metric_ == LayoutEngine::TreemapMetric::EQUAL_SIZE) {
        settings_.default_treemap_metric = "equal-size";
    } else {
        settings_.default_treemap_metric = "file-size";
    }

    if (treemap_style_ == VirtualViewport::TreemapRenderStyle::CUSHION_TREEMAP) {
        settings_.default_treemap_style = "cushion";
    } else if (treemap_style_ == VirtualViewport::TreemapRenderStyle::FILE_TYPE_COLORS) {
        settings_.default_treemap_style = "file-type-colors";
    } else {
        settings_.default_treemap_style = "thumbnails";
    }

    settings_.default_row_height = target_height_;
    settings_.hierarchy_thumbnail_threshold = hierarchy_thumbnail_threshold_;
    settings_.deduplicate_flat_views = deduplicate_flat_views_;
    settings_.include_pdfs = include_pdfs_;
    settings_.include_office = include_office_;
    settings_.include_archives = include_archives_;
    settings_.sift_thumbnail_size = sift_thumbnail_size_;
    settings_.info_panel_visible = info_panel_visible_;
    settings_.info_panel_width = info_panel_width_;
    settings_.info_panel_font_size = info_panel_->get_font_size();
    settings_.show_minimap = viewport_->show_minimap();

    if (current_sort_criteria_ != ImageStore::SortCriteria::SIMILARITY_FAST &&
        current_sort_criteria_ != ImageStore::SortCriteria::SIMILARITY_ACCURATE) {
        settings_.default_sort_order = get_sort_order_string();
    }

    // Save default view size as well, even if save_window_size is false
    settings_.window_width = w();
    settings_.window_height = h();
    if (x() >= 0 && y() >= 0) {
        settings_.window_x = x();
        settings_.window_y = y();
    }

    settings_.save();

    std::string msg = "  View configuration saved (" + settings_.default_layout + ", " +
                      std::to_string(settings_.window_width) + "x" + std::to_string(settings_.window_height) + ")";
    statusbar_->copy_label(msg.c_str());
    statusbar_->redraw();

    if (statusbar_hint_ && viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
        statusbar_hint_->copy_label("View config saved  ");
        statusbar_hint_->show();
        statusbar_hint_->redraw();
    }
}

std::string MainWindow::get_sort_order_string() const {
    switch (current_sort_criteria_) {
        case ImageStore::SortCriteria::ALPHABETICAL:
            return sort_ascending_ ? "alphabetical-asc" : "alphabetical-desc";
        case ImageStore::SortCriteria::FILE_SIZE:
            return sort_ascending_ ? "file-size-asc" : "file-size-desc";
        case ImageStore::SortCriteria::TIMESTAMP:
            return sort_ascending_ ? "date-asc" : "date-desc";
        case ImageStore::SortCriteria::EXIF_DATE:
            return sort_ascending_ ? "exif-date-asc" : "exif-date-desc";
        case ImageStore::SortCriteria::PIXEL_AREA:
            return sort_ascending_ ? "pixel-area-asc" : "pixel-area-desc";
        case ImageStore::SortCriteria::ASPECT_RATIO:
            return sort_ascending_ ? "aspect-ratio-asc" : "aspect-ratio-desc";
        case ImageStore::SortCriteria::DUPLICATE_COUNT:
            return sort_ascending_ ? "duplicate-count-asc" : "duplicate-count-desc";
        default:
            return "alphabetical-asc";
    }
}

void MainWindow::apply_sort_order_string(const std::string& order_str) {
    const std::string s = view_config::to_lower_ascii(order_str);

    if (s == "alphabetical-desc" || s == "name-desc" || s == "za" || s == "z-a") {
        current_sort_criteria_ = ImageStore::SortCriteria::ALPHABETICAL;
        sort_ascending_ = false;
    } else if (s == "file-size-asc" || s == "size-asc" || s == "smallest") {
        current_sort_criteria_ = ImageStore::SortCriteria::FILE_SIZE;
        sort_ascending_ = true;
    } else if (s == "file-size-desc" || s == "file-size" || s == "size-desc" || s == "largest") {
        current_sort_criteria_ = ImageStore::SortCriteria::FILE_SIZE;
        sort_ascending_ = false;
    } else if (s == "date-asc" || s == "timestamp-asc" || s == "oldest") {
        current_sort_criteria_ = ImageStore::SortCriteria::TIMESTAMP;
        sort_ascending_ = true;
    } else if (s == "date-desc" || s == "timestamp-desc" || s == "date" || s == "timestamp" || s == "newest") {
        current_sort_criteria_ = ImageStore::SortCriteria::TIMESTAMP;
        sort_ascending_ = false;
    } else if (s == "exif-date-asc" || s == "date-taken-asc") {
        current_sort_criteria_ = ImageStore::SortCriteria::EXIF_DATE;
        sort_ascending_ = true;
    } else if (s == "exif-date-desc" || s == "exif-date" || s == "date-taken-desc" || s == "date-taken") {
        current_sort_criteria_ = ImageStore::SortCriteria::EXIF_DATE;
        sort_ascending_ = false;
    } else if (s == "pixel-area-asc" || s == "area-asc") {
        current_sort_criteria_ = ImageStore::SortCriteria::PIXEL_AREA;
        sort_ascending_ = true;
    } else if (s == "pixel-area-desc" || s == "pixel-area" || s == "area-desc") {
        current_sort_criteria_ = ImageStore::SortCriteria::PIXEL_AREA;
        sort_ascending_ = false;
    } else if (s == "aspect-ratio-asc" || s == "aspect-asc") {
        current_sort_criteria_ = ImageStore::SortCriteria::ASPECT_RATIO;
        sort_ascending_ = true;
    } else if (s == "aspect-ratio-desc" || s == "aspect-ratio" || s == "aspect-desc") {
        current_sort_criteria_ = ImageStore::SortCriteria::ASPECT_RATIO;
        sort_ascending_ = false;
    } else if (s == "duplicate-count-asc" || s == "duplicates-asc") {
        current_sort_criteria_ = ImageStore::SortCriteria::DUPLICATE_COUNT;
        sort_ascending_ = true;
    } else if (s == "duplicate-count-desc" || s == "duplicate-count" || s == "duplicates-desc" || s == "duplicates") {
        current_sort_criteria_ = ImageStore::SortCriteria::DUPLICATE_COUNT;
        sort_ascending_ = false;
    } else {
        current_sort_criteria_ = ImageStore::SortCriteria::ALPHABETICAL;
        sort_ascending_ = true;
    }
}




bool MainWindow::queue_thumbnail(size_t id, const std::string& path, const std::string& hash,
        ThumbQuality quality, bool urgent, uint64_t generation, int w, int h, uint64_t revision) {
    if (scheduler_.queue_thumbnail(store_, pipeline_, id, path, hash, quality, urgent, generation, w, h, revision)) {
        return true;
    }
    if (urgent) {
        reprioritize_pending_ = true;
        last_resize_time_ = std::chrono::steady_clock::now();
    }
    return false;
}

void MainWindow::update_navigation() {
    const std::string location = directory_filter_.empty() ? directory_ : directory_filter_;
    if (location != breadcrumb_location_) {
        breadcrumb_location_ = location;
        breadcrumbs_->clear(); breadcrumb_paths_.clear();
        std::filesystem::path root(normalize_path(directory_));
        std::filesystem::path current = root;
        breadcrumb_paths_.push_back(root.string());
        const auto relative = std::filesystem::path(normalize_path(location)).lexically_relative(root);
        for (const auto& part : relative) {
            if (part == "." || part.empty()) continue;
            if (part == "..") break;
            current /= part;
            breadcrumb_paths_.push_back(current.string());
        }
        std::string trail;
        for (size_t i = 0; i < breadcrumb_paths_.size(); ++i) {
            std::string name = std::filesystem::path(breadcrumb_paths_[i]).filename().string();
            if (name.empty()) name = "Root";
            if (i) trail += "  >  ";
            trail += name;
            const std::string menu_label = std::string(i * 2, ' ') + name;
            breadcrumbs_->add(menu_label.c_str(), 0, [](Fl_Widget* widget, void* value) {
                auto* win = static_cast<MainWindow*>(widget->window());
                const size_t index = reinterpret_cast<uintptr_t>(value);
                if (index >= win->breadcrumb_paths_.size()) return;
                const auto path = win->breadcrumb_paths_[index];
                if (win->viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) win->exit_single_image_mode();
                win->apply_directory_filter(path);
                win->viewport_->take_focus();
            }, reinterpret_cast<void*>(i));
        }
        breadcrumbs_->copy_label(trail.c_str());
        breadcrumbs_->copy_tooltip(location.c_str());
    }
    layout_choice_->value(static_cast<int>(active_layout_));
    const auto& diagnostic = background_error_.empty() ? watch_status_ : background_error_;
    retry_button_->copy_label(diagnostic.empty() ? "Rescan (F5)" : "Retry (F5)");
    retry_button_->copy_tooltip(diagnostic.empty() ? "Rescan files and retry background services" : diagnostic.c_str());
    if (directory_filter_.empty() && viewport_->current_mode() != VirtualViewport::ViewMode::SINGLE_IMAGE) up_button_->deactivate();
    else up_button_->activate();
}

void MainWindow::show_cache_info_dialog() {
    namespace fs = std::filesystem;
    auto fmt_bytes = [](uint64_t bytes) -> std::string {
        char buf[64];
        if (bytes >= 1024ULL * 1024 * 1024) {
            std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
        } else if (bytes >= 1024ULL * 1024) {
            std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
        } else if (bytes >= 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
        } else {
            std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
        }
        return buf;
    };

    uint64_t db_bytes = 0;
    std::error_code ec;
    if (!db_path_.empty() && fs::is_directory(db_path_, ec)) {
        for (const auto& entry : fs::recursive_directory_iterator(
                 db_path_, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) { ec.clear(); continue; }
            std::error_code f_ec;
            if (entry.is_regular_file(f_ec) && !f_ec) {
                auto sz = entry.file_size(f_ec);
                if (!f_ec) db_bytes += sz;
            }
        }
    } else if (!db_path_.empty() && fs::is_regular_file(db_path_, ec)) {
        db_bytes = fs::file_size(db_path_, ec);
    }

    const std::string tiles_dir = (fs::path(cache_dir_) / "tiles").string();
    const auto stats = TileManager::inspect_disk_cache(tiles_dir);
    std::string limit_str = (settings_.tile_cache_max_mb > 0)
        ? (std::to_string(settings_.tile_cache_max_mb) + " MB")
        : "Unlimited";

    std::string msg =
        "Cache Directory:\n  " + cache_dir_ + "\n\n"
        "LMDB Database:\n  " + db_path_ + "\n  Size: " + fmt_bytes(db_bytes) + "\n\n"
        "Tile Pyramid Cache:\n  " + tiles_dir + "\n  Pyramids: " + std::to_string(stats.pyramid_count) +
        " (" + std::to_string(stats.file_count) + " files)\n  Size: " + fmt_bytes(stats.total_bytes) +
        "\n  Configured Limit: " + limit_str;
    fl_message("%s", msg.c_str());
}

void MainWindow::clear_tile_cache() {
    if (fl_choice("Remove all cached tile pyramids from disk?", "Cancel", "Clear Tile Cache", nullptr) != 1) {
        return;
    }
    const std::string tiles_dir = (std::filesystem::path(cache_dir_) / "tiles").string();
    uint64_t freed = 0;
    if (tile_manager_) {
        freed = tile_manager_->clear_all_tiles();
    } else {
        freed = TileManager::clear_disk_cache(tiles_dir);
    }
    char buf[128];
    std::snprintf(buf, sizeof(buf), "  Cleared tile cache (%.1f MB freed).",
                  static_cast<double>(freed) / (1024.0 * 1024.0));
    statusbar_->copy_label(buf);
    statusbar_->redraw();
    if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
        const size_t id = viewport_->current_single_image();
        if (store_.contains(id)) {
            enter_single_image_mode(id, store_.get(id).filepath);
        }
    }
}

void MainWindow::set_tile_cache_limit_mb(int mb) {
    settings_.tile_cache_max_mb = std::max(0, mb);
    settings_.save();
    const uint64_t quota_bytes = static_cast<uint64_t>(settings_.tile_cache_max_mb) * 1024ULL * 1024ULL;
    if (tile_manager_) {
        tile_manager_->set_disk_cache_quota_bytes(quota_bytes);
    }
    if (quota_bytes > 0) {
        const std::string tiles_dir = (std::filesystem::path(cache_dir_) / "tiles").string();
        std::string keep_hash;
        if (viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE) {
            const size_t id = viewport_->current_single_image();
            if (store_.contains(id)) keep_hash = store_.get(id).content_hash;
        }
        const uint64_t freed = TileManager::enforce_disk_cache_quota(tiles_dir, quota_bytes, keep_hash);
        if (freed > 0) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "  Tile cache limit set to %d MB (reclaimed %.1f MB).",
                          settings_.tile_cache_max_mb, static_cast<double>(freed) / (1024.0 * 1024.0));
            statusbar_->copy_label(buf);
            statusbar_->redraw();
        }
    }
    rebuild_menu();
}

void MainWindow::rescan_and_retry() {
    const auto id = viewport_->current_single_image();
    const bool viewing = viewport_->current_mode() == VirtualViewport::ViewMode::SINGLE_IMAGE;
    stop_session();
    background_error_.clear();
    statusbar_->tooltip(nullptr);
    pending_db_build_.clear();
    scheduler_.reset();
    db_build_total_ = 0;
    scan_complete_ = false;
    for (auto image : store_.order()) {
        auto& entry = store_.get(image);
        entry.last_requested_generation = 0;
        if (entry.best_quality == ThumbQuality::FAILED) entry.best_quality = ThumbQuality::NONE;
    }
    start();
    if (viewing && store_.contains(id)) enter_single_image_mode(id, store_.get(id).filepath);
    else { layout_dirty_ = true; recompute_layout(true); }
    viewport_->take_focus();
}
