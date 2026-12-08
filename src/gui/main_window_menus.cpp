#include "main_window.h"
#include "../database.h"
#include "../view_config.h"
#include <FL/Fl.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/fl_ask.H>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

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

