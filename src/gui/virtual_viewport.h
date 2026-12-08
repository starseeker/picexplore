#pragma once

#include <FL/Fl_Widget.H>
#include <FL/Fl_Scrollbar.H>
#include <functional>
#include <unordered_set>
#include <vector>
#include <string>
#include "image_store.h"
#include "layout_engine.h"
#include "tile_manager.h"
#include "file_type_colors.h"

class VirtualViewport : public Fl_Widget {
public:
    VirtualViewport(int x, int y, int w, int h, ImageStore& store);
    ~VirtualViewport();

    void set_layout(const LayoutEngine::LayoutResult* layout);
    void set_scroll_offset(int y);
    int scroll_offset() const { return scroll_offset_; }

    enum class ViewMode { GRID, SINGLE_IMAGE };
    ViewMode current_mode() const { return view_mode_; }

    enum class TreemapRenderStyle {
        ALL_THUMBNAILS,
        CUSHION_TREEMAP,
        FILE_TYPE_COLORS
    };

    void set_treemap_render_style(TreemapRenderStyle style) {
        if (treemap_render_style_ != style) {
            treemap_render_style_ = style;
            redraw();
        }
    }
    TreemapRenderStyle treemap_render_style() const { return treemap_render_style_; }

    void enter_single_image(size_t raw_idx);
    void exit_single_image();
    size_t current_single_image() const { return single_idx_; }
    
    void set_full_res_image(std::vector<uint8_t> rgb, int w, int h);
    void set_animation_frames(std::vector<std::vector<uint8_t>> frames, std::vector<int> delays_ms, int w, int h);
    void toggle_animation_play();
    void step_animation_frame(int delta);
    bool is_animated() const { return anim_frames_.size() > 1; }
    bool is_animation_playing() const { return anim_playing_; }
    size_t animation_frame_index() const { return anim_frame_idx_; }
    size_t animation_frame_count() const { return anim_frames_.size(); }
    void set_load_error(const std::string& message) { load_error_ = message; redraw(); }
    void mark_full_res_ready();
    void set_tile_manager(class TileManager* tm, const std::string& hash, int orig_w, int orig_h);

    int scroll_to_image(size_t raw_idx);
    bool gallery_key(int key, bool extend_selection = false);
    std::function<void(int)> on_gallery_scroll;

    void set_selected_image(size_t raw_idx);
    void toggle_selected_image(size_t raw_idx);
    void select_range_to(size_t raw_idx);
    void select_all_visible();
    void clear_selection();
    bool is_image_selected(size_t raw_idx) const { return selected_indices_.count(raw_idx) != 0; }
    size_t get_selected_image() const { return selected_idx_; }
    size_t selected_count() const { return selected_indices_.size(); }
    std::vector<size_t> get_selected_images() const;

    void apply_updates(const std::vector<size_t>& changed_indices);

    std::vector<size_t> get_visible_indices(int margin_y = 0) const;
    std::vector<LayoutEngine::LayoutResult::Box> get_visible_boxes(int margin_y = 0) const;

    int content_width() const { return w(); }

    void set_show_minimap(bool show) {
        show_minimap_ = show;
        redraw();
    }
    bool show_minimap() const { return show_minimap_; }

    void set_hierarchy_thumbnail_threshold(double threshold) {
        hierarchy_thumbnail_threshold_ = threshold;
        redraw();
    }
    double get_hierarchy_thumbnail_threshold() const { return hierarchy_thumbnail_threshold_; }

    void reset_zoom();
    void zoom_in_center();
    void zoom_out_center();
    void zoom_actual_size();
    float get_zoom() const { return zoom_; }
    std::string get_current_single_image_path() const;

    std::function<void(const std::string&)> on_image_clicked;
    std::function<void(const std::string&)> on_image_double_clicked;
    std::function<void(const std::string&)> on_directory_clicked;
    std::function<void()> on_exit_single_image;
    std::function<void(int)> on_navigate_single_image;
    std::function<void()> on_escape_pressed;
    std::function<void()> on_selection_changed;
    std::function<void(size_t frame_idx, size_t total_frames, bool playing)> on_animation_state_changed;
    std::function<void(int screen_x, int screen_y, const std::string& hit_image, const std::string& hit_dir)> on_context_menu;

    void resize(int x, int y, int w, int h) override;

protected:
    void draw() override;
    int handle(int event) override;

private:
    friend struct MainWindowTestAccess;
    ImageStore& store_;
    const LayoutEngine::LayoutResult* layout_ = nullptr;
    int scroll_offset_ = 0;

    size_t selected_idx_ = (size_t)-1;
    size_t selection_anchor_ = (size_t)-1;
    std::unordered_set<size_t> selected_indices_;

    ViewMode view_mode_ = ViewMode::GRID;
    TreemapRenderStyle treemap_render_style_ = TreemapRenderStyle::ALL_THUMBNAILS;
    double hierarchy_thumbnail_threshold_ = 1.0;

    size_t   single_idx_ = 0;
    float    zoom_ = 0.0f;   // 0 = fit-to-window
    float    pan_x_ = 0.0f, pan_y_ = 0.0f;
    std::vector<uint8_t> full_res_rgb_;
    int      full_res_w_ = 0, full_res_h_ = 0;
    bool     full_res_ready_ = false;
    std::string load_error_;

    // Multi-frame animation state (animated GIF / WebP)
    std::vector<std::vector<uint8_t>> anim_frames_;
    std::vector<int> anim_delays_ms_;
    size_t anim_frame_idx_ = 0;
    bool anim_playing_ = false;
    void stop_animation();
    void show_animation_frame(size_t idx);
    static void anim_timer_cb(void* data);

    // Used for panning
    int last_drag_x_ = 0;
    int last_drag_y_ = 0;
    
    // Tiled rendering
    class TileManager* tile_manager_ = nullptr;
    std::string tile_hash_;
    int tile_orig_w_ = 0;
    int tile_orig_h_ = 0;

    // Minimap / Navigator
    struct MinimapGeometry {
        int box_x = 0, box_y = 0, box_w = 0, box_h = 0;
        int img_x = 0, img_y = 0, img_w = 0, img_h = 0;
        int proxy_x = 0, proxy_y = 0, proxy_w = 0, proxy_h = 0;
        bool is_valid = false;
    };

    MinimapGeometry compute_minimap_geometry(float target_orig_w, float target_orig_h) const;
    void draw_minimap(float target_orig_w, float target_orig_h, const uint8_t* thumb_data, int thumb_w, int thumb_h);
    bool minimap_dragging_ = false;
    bool show_minimap_ = true;

    std::vector<uint8_t> draw_tmp_buf_;
    std::vector<uint8_t> tint_tmp_buf_;
    std::vector<int>     x_coords_buf_;
    std::vector<double>  cushion_nx_buf_;
    std::vector<double>  cushion_ny_buf_;
    std::vector<uint8_t> cushion_rgb_buf_;

    void get_single_image_dims(float& out_w, float& out_h) const;
    void clamp_pan();
    const LayoutEngine::LayoutResult::Box* find_box_at(int mx, int my) const;

    void draw_single_image();
    void draw_grid();
    void draw_treemap();
};
