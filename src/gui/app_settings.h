#pragma once

#include <string>
#include <fstream>
#include <filesystem>

struct AppSettings {
    bool save_window_size = true;
    int window_width = 1024;
    int window_height = 768;
    int window_x = -1;
    int window_y = -1;
    double hierarchy_thumbnail_threshold = 1.0;
    bool deduplicate_flat_views = true;
    bool include_pdfs = true;
    bool include_office = true;
    bool include_archives = true;
    int sift_thumbnail_size = 512;
    std::string default_layout = "hierarchical-treemap";
    std::string default_treemap_metric = "file-size";
    std::string default_treemap_style = "thumbnails";
    double default_row_height = 150.0;
    std::string default_sort_order = "alphabetical-asc";
    bool info_panel_visible = false;
    int info_panel_width = 280;
    int info_panel_font_size = 12;
    bool show_minimap = true;
    std::string external_editor;
    int tile_cache_max_mb = 4096; // 4 GB default; 0 = unlimited

    static std::string get_cache_dir();
    static std::string get_settings_path();
    static std::string resolve_db_path(const std::string& explicit_db, const std::string& directory);

    void load();
    void save() const;
};
