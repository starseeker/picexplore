#include "virtual_viewport.h"
#include "cushion_shading.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <FL/fl_draw.H>
#include <FL/Fl.H>
#include "../third_party/stb/stb_image_resize2.h"

VirtualViewport::VirtualViewport(int x, int y, int w, int h, ImageStore& store)
    : Fl_Widget(x, y, w, h), store_(store) {
}

VirtualViewport::~VirtualViewport() {
    stop_animation();
}

void VirtualViewport::set_layout(const LayoutEngine::LayoutResult* layout) {
    layout_ = layout;
    redraw();
}

void VirtualViewport::set_scroll_offset(int y) {
    if (scroll_offset_ != y) {
        scroll_offset_ = y;
        redraw();
    }
}

void VirtualViewport::apply_updates(const std::vector<size_t>& changed_indices) {
    redraw();
}

void VirtualViewport::set_selected_image(size_t raw_idx) {
    selected_indices_.clear();
    selected_idx_ = raw_idx;
    selection_anchor_ = raw_idx;
    if (raw_idx != static_cast<size_t>(-1)) {
        selected_indices_.insert(raw_idx);
    }
    redraw();
}

void VirtualViewport::toggle_selected_image(size_t raw_idx) {
    if (raw_idx == static_cast<size_t>(-1)) return;
    if (selected_indices_.count(raw_idx)) {
        selected_indices_.erase(raw_idx);
        if (selected_idx_ == raw_idx) {
            selected_idx_ = selected_indices_.empty() ? static_cast<size_t>(-1) : *selected_indices_.begin();
        }
    } else {
        selected_indices_.insert(raw_idx);
        selected_idx_ = raw_idx;
        selection_anchor_ = raw_idx;
    }
    redraw();
}

void VirtualViewport::select_range_to(size_t raw_idx) {
    if (raw_idx == static_cast<size_t>(-1)) return;
    if (!layout_ || layout_->boxes.empty() || selection_anchor_ == static_cast<size_t>(-1)) {
        set_selected_image(raw_idx);
        return;
    }
    size_t pos_a = static_cast<size_t>(-1);
    size_t pos_b = static_cast<size_t>(-1);
    for (size_t i = 0; i < layout_->boxes.size(); ++i) {
        if (layout_->boxes[i].image_index == selection_anchor_) pos_a = i;
        if (layout_->boxes[i].image_index == raw_idx) pos_b = i;
    }
    if (pos_a == static_cast<size_t>(-1) || pos_b == static_cast<size_t>(-1)) {
        set_selected_image(raw_idx);
        return;
    }
    if (pos_a > pos_b) std::swap(pos_a, pos_b);
    selected_indices_.clear();
    for (size_t i = pos_a; i <= pos_b; ++i) {
        selected_indices_.insert(layout_->boxes[i].image_index);
    }
    selected_idx_ = raw_idx;
    redraw();
}

void VirtualViewport::select_all_visible() {
    selected_indices_.clear();
    if (!layout_) {
        selected_idx_ = static_cast<size_t>(-1);
        selection_anchor_ = static_cast<size_t>(-1);
        redraw();
        return;
    }
    for (const auto& box : layout_->boxes) {
        if (store_.contains(box.image_index)) {
            selected_indices_.insert(box.image_index);
        }
    }
    if (!layout_->boxes.empty()) {
        if (selected_idx_ == static_cast<size_t>(-1) || !selected_indices_.count(selected_idx_)) {
            selected_idx_ = layout_->boxes.front().image_index;
        }
        if (selection_anchor_ == static_cast<size_t>(-1)) {
            selection_anchor_ = layout_->boxes.front().image_index;
        }
    }
    redraw();
}

void VirtualViewport::clear_selection() {
    if (selected_indices_.empty() && selected_idx_ == static_cast<size_t>(-1)) return;
    selected_indices_.clear();
    selected_idx_ = static_cast<size_t>(-1);
    selection_anchor_ = static_cast<size_t>(-1);
    redraw();
}

std::vector<size_t> VirtualViewport::get_selected_images() const {
    std::vector<size_t> out;
    if (selected_indices_.empty()) return out;
    out.reserve(selected_indices_.size());
    if (layout_) {
        for (const auto& box : layout_->boxes) {
            if (selected_indices_.count(box.image_index) && store_.contains(box.image_index)) {
                out.push_back(box.image_index);
            }
        }
        if (!out.empty()) return out;
    }
    for (size_t id : selected_indices_) {
        if (store_.contains(id)) out.push_back(id);
    }
    return out;
}

std::vector<LayoutEngine::LayoutResult::Box> VirtualViewport::get_visible_boxes(int margin_y) const {
    std::vector<LayoutEngine::LayoutResult::Box> visible;
    if (!layout_) return visible;

    if (layout_->layout_type == LayoutEngine::LayoutType::TREEMAP ||
        layout_->layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        for (const auto& box : layout_->boxes) {
            // Only consider boxes large enough to warrant an active in-memory decoded thumbnail.
            // This prevents sub-pixel / 1px / 2px tiles from disabling LRU memory eviction.
            if (box.w >= hierarchy_thumbnail_threshold_ && box.h >= hierarchy_thumbnail_threshold_) {
                visible.push_back(box);
            }
        }
        return visible;
    }

    int view_top = scroll_offset_ - margin_y;
    int view_bottom = scroll_offset_ + h() + margin_y;

    // Fast O(log N) binary search for the first box that could overlap view_top
    auto it = std::lower_bound(layout_->boxes.begin(), layout_->boxes.end(), static_cast<double>(view_top),
        [](const auto& b, double top) {
            return (b.y + b.h) < top;
        });

    for (; it != layout_->boxes.end(); ++it) {
        if (it->y > view_bottom) break;
        if (it->y + it->h >= view_top) {
            visible.push_back(*it);
        }
    }
    return visible;
}

std::vector<size_t> VirtualViewport::get_visible_indices(int margin_y) const {
    auto boxes = get_visible_boxes(margin_y);
    std::vector<size_t> visible;
    visible.reserve(boxes.size());
    for (const auto& box : boxes) {
        visible.push_back(box.image_index);
    }
    return visible;
}

void VirtualViewport::draw() {
    if (view_mode_ == ViewMode::SINGLE_IMAGE) {
        draw_single_image();
    } else if (layout_ && (layout_->layout_type == LayoutEngine::LayoutType::TREEMAP ||
                          layout_->layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP)) {
        draw_treemap();
    } else {
        draw_grid();
    }
}

static void fast_scale_image(const uint8_t* src, int sw, int sh,
                             uint8_t* dst, int dw, int dh,
                             std::vector<int>& x_coords_buf) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    if (sw == dw && sh == dh) {
        std::memcpy(dst, src, (size_t)dw * dh * 3);
        return;
    }

    x_coords_buf.resize(dw);
    int* x_coords = x_coords_buf.data();
    for (int x = 0; x < dw; ++x) {
        x_coords[x] = ((x * sw) / dw) * 3;
    }

    int src_stride = sw * 3;
    int dst_stride = dw * 3;

    for (int y = 0; y < dh; ++y) {
        int sy = (y * sh) / dh;
        if (sy >= sh) sy = sh - 1;
        const uint8_t* src_row = src + sy * src_stride;
        uint8_t* dst_row = dst + y * dst_stride;

        for (int x = 0; x < dw; ++x) {
            int sx_off = x_coords[x];
            dst_row[x * 3 + 0] = src_row[sx_off + 0];
            dst_row[x * 3 + 1] = src_row[sx_off + 1];
            dst_row[x * 3 + 2] = src_row[sx_off + 2];
        }
    }
}

static void fast_center_crop_scale_image(const uint8_t* src, int sw, int sh,
                                         uint8_t* dst, int dw, int dh,
                                         std::vector<int>& x_coords_buf) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    double src_ar = (double)sw / sh;
    double dst_ar = (double)dw / dh;

    double crop_w = sw;
    double crop_h = sh;
    double crop_x = 0.0;
    double crop_y = 0.0;

    if (src_ar > dst_ar) {
        crop_w = sh * dst_ar;
        crop_x = (sw - crop_w) / 2.0;
    } else {
        crop_h = sw / dst_ar;
        crop_y = (sh - crop_h) / 2.0;
    }

    x_coords_buf.resize(dw);
    int* x_coords = x_coords_buf.data();
    for (int x = 0; x < dw; ++x) {
        int sx = static_cast<int>(crop_x + (x * crop_w) / dw);
        if (sx < 0) sx = 0;
        if (sx >= sw) sx = sw - 1;
        x_coords[x] = sx * 3;
    }

    int src_stride = sw * 3;
    int dst_stride = dw * 3;

    for (int y = 0; y < dh; ++y) {
        int sy = static_cast<int>(crop_y + (y * crop_h) / dh);
        if (sy < 0) sy = 0;
        if (sy >= sh) sy = sh - 1;

        const uint8_t* src_row = src + sy * src_stride;
        uint8_t* dst_row = dst + y * dst_stride;

        for (int x = 0; x < dw; ++x) {
            int sx_off = x_coords[x];
            dst_row[x * 3 + 0] = src_row[sx_off + 0];
            dst_row[x * 3 + 1] = src_row[sx_off + 1];
            dst_row[x * 3 + 2] = src_row[sx_off + 2];
        }
    }
}

static void fast_subrect_scale_image(const uint8_t* src, int sw, int sh,
                                     double s0, double t0, double s1, double t1,
                                     uint8_t* dst, int dw, int dh,
                                     std::vector<int>& x_coords_buf) {
    if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;

    x_coords_buf.resize(dw * 4);
    int* lut = x_coords_buf.data();

    double src_x0 = s0 * sw;
    double src_span_x = (s1 - s0) * sw;

    for (int x = 0; x < dw; ++x) {
        double fx = src_x0 + (x * src_span_x) / dw;
        int ix0 = std::clamp(static_cast<int>(std::floor(fx)), 0, sw - 1);
        int ix1 = std::min(sw - 1, ix0 + 1);
        int wx1 = std::clamp(static_cast<int>((fx - ix0) * 256.0), 0, 256);
        int wx0 = 256 - wx1;
        lut[x * 4 + 0] = ix0 * 3;
        lut[x * 4 + 1] = ix1 * 3;
        lut[x * 4 + 2] = wx0;
        lut[x * 4 + 3] = wx1;
    }

    double src_y0 = t0 * sh;
    double src_span_y = (t1 - t0) * sh;

    int src_stride = sw * 3;
    int dst_stride = dw * 3;

    for (int y = 0; y < dh; ++y) {
        double fy = src_y0 + (y * src_span_y) / dh;
        int iy0 = std::clamp(static_cast<int>(std::floor(fy)), 0, sh - 1);
        int iy1 = std::min(sh - 1, iy0 + 1);
        int wy1 = std::clamp(static_cast<int>((fy - iy0) * 256.0), 0, 256);
        int wy0 = 256 - wy1;

        const uint8_t* r0 = src + iy0 * src_stride;
        const uint8_t* r1 = src + iy1 * src_stride;
        uint8_t* dst_row = dst + y * dst_stride;

        for (int x = 0; x < dw; ++x) {
            int x0_off = lut[x * 4 + 0];
            int x1_off = lut[x * 4 + 1];
            int wx0 = lut[x * 4 + 2];
            int wx1 = lut[x * 4 + 3];

            for (int c = 0; c < 3; ++c) {
                int top = (r0[x0_off + c] * wx0 + r0[x1_off + c] * wx1) >> 8;
                int bot = (r1[x0_off + c] * wx0 + r1[x1_off + c] * wx1) >> 8;
                dst_row[x * 3 + c] = static_cast<uint8_t>((top * wy0 + bot * wy1) >> 8);
            }
        }
    }
}

static void fast_subrect_tile_scale(const uint8_t* src, int sw, int sh,
                                    int full_w, int full_h,
                                    int sub_x, int sub_y,
                                    uint8_t* dst, int out_w, int out_h,
                                    std::vector<int>& x_coords_buf) {
    if (!src || !dst || sw <= 0 || sh <= 0 || full_w <= 0 || full_h <= 0 || out_w <= 0 || out_h <= 0) return;

    const int src_stride = sw * 3;
    const int dst_stride = out_w * 3;

    if (full_w < sw || full_h < sh) {
        // 2x2 box-averaged downscaling over only the clipped sub-rectangle [sub_x, sub_x + out_w).
        x_coords_buf.resize(static_cast<size_t>(out_w) * 2);
        int* x_coords = x_coords_buf.data();
        for (int ox = 0; ox < out_w; ++ox) {
            const int x = sub_x + ox;
            int sx0 = static_cast<int>((static_cast<int64_t>(x) * sw) / full_w);
            int sx1 = static_cast<int>((static_cast<int64_t>(x + 1) * sw) / full_w) - 1;
            if (sx1 < sx0) sx1 = sx0;
            int sx_mid0 = std::clamp((sx0 * 3 + sx1) / 4, 0, sw - 1);
            int sx_mid1 = std::clamp((sx0 + sx1 * 3) / 4, 0, sw - 1);
            x_coords[ox * 2 + 0] = sx_mid0 * 3;
            x_coords[ox * 2 + 1] = sx_mid1 * 3;
        }

        for (int oy = 0; oy < out_h; ++oy) {
            const int y = sub_y + oy;
            int sy0 = static_cast<int>((static_cast<int64_t>(y) * sh) / full_h);
            int sy1 = static_cast<int>((static_cast<int64_t>(y + 1) * sh) / full_h) - 1;
            if (sy1 < sy0) sy1 = sy0;
            int sy_mid0 = std::clamp((sy0 * 3 + sy1) / 4, 0, sh - 1);
            int sy_mid1 = std::clamp((sy0 + sy1 * 3) / 4, 0, sh - 1);

            const uint8_t* r0 = src + static_cast<size_t>(sy_mid0) * src_stride;
            const uint8_t* r1 = src + static_cast<size_t>(sy_mid1) * src_stride;
            uint8_t* dst_row = dst + static_cast<size_t>(oy) * dst_stride;

            for (int ox = 0; ox < out_w; ++ox) {
                const int off0 = x_coords[ox * 2 + 0];
                const int off1 = x_coords[ox * 2 + 1];
                for (int c = 0; c < 3; ++c) {
                    const int sum = r0[off0 + c] + r0[off1 + c] + r1[off0 + c] + r1[off1 + c];
                    dst_row[ox * 3 + c] = static_cast<uint8_t>((sum + 2) >> 2);
                }
            }
        }
    } else {
        // Crisp nearest-neighbor upscaling over only the clipped sub-rectangle.
        x_coords_buf.resize(static_cast<size_t>(out_w));
        int* x_coords = x_coords_buf.data();
        for (int ox = 0; ox < out_w; ++ox) {
            const int x = sub_x + ox;
            int sx = static_cast<int>((static_cast<int64_t>(x) * sw) / full_w);
            sx = std::clamp(sx, 0, sw - 1);
            x_coords[ox] = sx * 3;
        }

        for (int oy = 0; oy < out_h; ++oy) {
            const int y = sub_y + oy;
            int sy = static_cast<int>((static_cast<int64_t>(y) * sh) / full_h);
            sy = std::clamp(sy, 0, sh - 1);
            const uint8_t* src_row = src + static_cast<size_t>(sy) * src_stride;
            uint8_t* dst_row = dst + static_cast<size_t>(oy) * dst_stride;

            for (int ox = 0; ox < out_w; ++ox) {
                const int sx_off = x_coords[ox];
                dst_row[ox * 3 + 0] = src_row[sx_off + 0];
                dst_row[ox * 3 + 1] = src_row[sx_off + 1];
                dst_row[ox * 3 + 2] = src_row[sx_off + 2];
            }
        }
    }
}

static void fast_scale_tile(const uint8_t* src, int sw, int sh,
                            uint8_t* dst, int dw, int dh,
                            std::vector<int>& x_coords_buf) {
    fast_subrect_tile_scale(src, sw, sh, dw, dh, 0, 0, dst, dw, dh, x_coords_buf);
}

static void render_cushion_shading(
    uint8_t* dst, int dw, int dh,
    double origin_x, double origin_y,
    double ax, double bx, double ay, double by,
    uint8_t base_r, uint8_t base_g, uint8_t base_b,
    std::vector<double>& nx_buf,
    std::vector<double>& ny_buf)
{
    cushion_shading::render_rect(
        dst, dw, dh, 0, 0, dw, dh,
        origin_x, origin_y, static_cast<double>(dw), static_cast<double>(dh),
        ax, bx, ay, by, base_r, base_g, base_b, nx_buf, ny_buf);
}

void VirtualViewport::draw_grid() {
    fl_color(fl_rgb_color(38, 38, 38)); 
    fl_rectf(x(), y(), w(), h());

    if (!layout_) return;

    int view_top = scroll_offset_;
    int view_bottom = scroll_offset_ + h();

    fl_push_clip(x(), y(), w(), h());

    // Fast O(log N) binary search for the first visible box
    auto it = std::lower_bound(layout_->boxes.begin(), layout_->boxes.end(), static_cast<double>(view_top),
        [](const auto& b, double top) {
            return (b.y + b.h) < top;
        });

    for (; it != layout_->boxes.end(); ++it) {
        const auto& box = *it;
        if (box.y > view_bottom) break;
        if (box.y + box.h < view_top) continue;

        int draw_x = static_cast<int>(x() + box.x);
        int draw_y = static_cast<int>(y() + box.y - scroll_offset_);
        int draw_w = static_cast<int>(box.w);
        int draw_h = static_cast<int>(box.h);

        bool is_selected = is_image_selected(box.image_index);
        if (is_selected) {
            fl_color(box.image_index == selected_idx_ ? fl_rgb_color(60, 160, 255) : fl_rgb_color(45, 120, 200));
            fl_rectf(draw_x - 3, draw_y - 3, draw_w + 6, draw_h + 6);
        }

        if (!store_.contains(box.image_index)) continue;
        auto& entry = store_.get(box.image_index);
        const uint8_t* img_data = nullptr;
        
        if (entry.best_quality != ThumbQuality::NONE && !entry.scaled.rgb_data.empty()) {
            if (entry.scaled.width == draw_w && entry.scaled.height == draw_h) {
                img_data = entry.scaled.rgb_data.data();
            } else if (entry.scaled.width > 0 && entry.scaled.height > 0 && draw_w > 0 && draw_h > 0) {
                draw_tmp_buf_.resize(static_cast<size_t>(draw_w) * draw_h * 3);
                fast_scale_image(entry.scaled.rgb_data.data(),
                                 entry.scaled.width, entry.scaled.height,
                                 draw_tmp_buf_.data(), draw_w, draw_h,
                                 x_coords_buf_);
                img_data = draw_tmp_buf_.data();
            }
        }

        if (!img_data) {
            if (is_selected) {
                fl_color(fl_rgb_color(35, 75, 125));
                fl_rectf(draw_x, draw_y, draw_w, draw_h);
                fl_color(fl_rgb_color(100, 200, 255));
                fl_rect(draw_x, draw_y, draw_w, draw_h);
            } else {
                fl_color(FL_DARK3);
                fl_rectf(draw_x, draw_y, draw_w, draw_h);
                fl_color(FL_WHITE);
                fl_rect(draw_x, draw_y, draw_w, draw_h);
            }

            // Draw placeholder text
            std::filesystem::path p(entry.filepath);
            std::string filename = p.filename().string();
            std::string text;
            
            if (entry.best_quality == ThumbQuality::FAILED) {
                text = "X\n[FAILED]\n" + filename;
                fl_color(fl_rgb_color(200, 50, 50)); // Red border for failed
                fl_rect(draw_x, draw_y, draw_w, draw_h);
            } else {
                std::string ext = p.extension().string();
                if (!ext.empty()) ext = ext.substr(1); // Remove leading dot
                for (auto& c : ext) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));

                text = filename + "\n";
                if (entry.original_width > 0 && entry.original_height > 0) {
                    text += std::to_string(entry.original_width) + "x" + std::to_string(entry.original_height) + "\n";
                }
                if (!ext.empty()) {
                    text += ext;
                }
            }

            fl_font(FL_HELVETICA, 12);
            fl_color(FL_LIGHT2); // Slightly dimmed white
            
            // Draw text centered and wrapped inside the box, with 10px padding
            fl_draw(text.c_str(), draw_x + 10, draw_y + 10, draw_w - 20, draw_h - 20, FL_ALIGN_CENTER | FL_ALIGN_WRAP, nullptr, 0);
        } else {
            if (is_selected) {
                // Tint whole image with a light blue overlay (blend 25% light blue: 120, 185, 255)
                tint_tmp_buf_.resize(draw_w * draw_h * 3);
                for (size_t i = 0; i < (size_t)draw_w * draw_h; ++i) {
                    uint8_t r = img_data[i * 3 + 0];
                    uint8_t g = img_data[i * 3 + 1];
                    uint8_t b = img_data[i * 3 + 2];
                    tint_tmp_buf_[i * 3 + 0] = static_cast<uint8_t>((r * 3 + 120) / 4);
                    tint_tmp_buf_[i * 3 + 1] = static_cast<uint8_t>((g * 3 + 185) / 4);
                    tint_tmp_buf_[i * 3 + 2] = static_cast<uint8_t>((b * 3 + 255) / 4);
                }
                fl_draw_image(tint_tmp_buf_.data(), draw_x, draw_y, draw_w, draw_h, 3, 0);
            } else {
                fl_draw_image(img_data, draw_x, draw_y, draw_w, draw_h, 3, 0);
            }
        }
    }

    fl_pop_clip();
}

void VirtualViewport::draw_treemap() {
    fl_color(fl_rgb_color(28, 28, 28)); 
    fl_rectf(x(), y(), w(), h());

    // Dense hierarchies can contain visible folders with all image leaves pruned.
    if (!layout_ || (layout_->boxes.empty() && layout_->container_boxes.empty())) {
        fl_font(FL_HELVETICA, 14);
        fl_color(fl_rgb_color(150, 150, 150));
        fl_draw("No images to display", x(), y(), w(), h(), FL_ALIGN_CENTER, nullptr, 0);
        return;
    }

    fl_push_clip(x(), y(), w(), h());

    if (layout_->layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        for (const auto& cbox : layout_->container_boxes) {
            int cx = static_cast<int>(x() + cbox.x);
            int cy = static_cast<int>(y() + cbox.y);
            int cw = static_cast<int>(cbox.w);
            int ch = static_cast<int>(cbox.h);

            if (cw <= 0 || ch <= 0) continue;

            if (cbox.depth == 0) {
                // Top parent navigation bar
                fl_color(fl_rgb_color(28, 38, 52));
                fl_rectf(cx, cy, cw, ch);

                fl_color(fl_rgb_color(55, 95, 145));
                fl_rect(cx, cy, cw, ch);

                fl_push_clip(cx + 6, cy + 1, cw - 12, ch - 2);
                fl_font(FL_HELVETICA_BOLD, 11);
                fl_color(fl_rgb_color(140, 200, 255));
                fl_draw(cbox.dir_name.c_str(), cx + 6, cy + 16);
                fl_pop_clip();
                continue;
            }

            ContainerKind ckind = classify_container_file(cbox.dir_path);
            if (ckind == ContainerKind::NotContainer) ckind = classify_container_file(cbox.dir_name);

            Fl_Color bg_tone;
            Fl_Color border_tone;
            Fl_Color hdr_tone;
            Fl_Color badge_bg;
            Fl_Color badge_fg = FL_WHITE;
            Fl_Color title_fg;
            std::string badge_text;

            if (ckind == ContainerKind::Pdf) {
                bg_tone = fl_rgb_color(32, 38, 52);
                border_tone = fl_rgb_color(90, 128, 188);
                hdr_tone = fl_rgb_color(40, 54, 82);
                badge_bg = fl_rgb_color(66, 108, 182);
                title_fg = fl_rgb_color(215, 232, 255);
                badge_text = "PDF";
            } else if (ckind == ContainerKind::Djvu) {
                bg_tone = fl_rgb_color(48, 32, 30);
                border_tone = fl_rgb_color(192, 96, 78);
                hdr_tone = fl_rgb_color(76, 40, 34);
                badge_bg = fl_rgb_color(178, 66, 48);
                title_fg = fl_rgb_color(255, 224, 214);
                badge_text = "DJVU";
            } else if (ckind == ContainerKind::OfficeZip || ckind == ContainerKind::LegacyDoc) {
                bg_tone = fl_rgb_color(26, 44, 46);
                border_tone = fl_rgb_color(68, 152, 148);
                hdr_tone = fl_rgb_color(28, 66, 68);
                badge_bg = fl_rgb_color(42, 132, 128);
                title_fg = fl_rgb_color(205, 245, 242);
                badge_text = container_badge_label(cbox.dir_path.empty() ? cbox.dir_name : cbox.dir_path);
            } else if (ckind == ContainerKind::Archive) {
                bg_tone = fl_rgb_color(46, 38, 28);
                border_tone = fl_rgb_color(185, 132, 62);
                hdr_tone = fl_rgb_color(74, 52, 28);
                badge_bg = fl_rgb_color(168, 108, 38);
                title_fg = fl_rgb_color(255, 234, 198);
                badge_text = container_badge_label(cbox.dir_path.empty() ? cbox.dir_name : cbox.dir_path);
            } else {
                if (cbox.depth == 1) {
                    bg_tone = fl_rgb_color(32, 34, 38);
                    border_tone = fl_rgb_color(65, 70, 80);
                } else if (cbox.depth == 2) {
                    bg_tone = fl_rgb_color(38, 40, 46);
                    border_tone = fl_rgb_color(80, 86, 98);
                } else {
                    bg_tone = fl_rgb_color(44, 46, 54);
                    border_tone = fl_rgb_color(95, 102, 116);
                }
                hdr_tone = fl_rgb_color(45, 48, 55);
                badge_bg = fl_rgb_color(66, 72, 84);
                badge_fg = fl_rgb_color(192, 198, 210);
                title_fg = fl_rgb_color(210, 215, 225);
                badge_text = "DIR";
            }

            fl_color(bg_tone);
            fl_rectf(cx, cy, cw, ch);

            fl_color(border_tone);
            fl_rect(cx, cy, cw, ch);

            // Draw directory / PDF / Office / Archive container header with crisp pill badge
            if (ch >= 36 && cw >= 60) {
                int hdr_h = 18;
                fl_color(hdr_tone);
                fl_rectf(cx + 1, cy + 1, cw - 2, hdr_h);

                fl_color(border_tone);
                fl_line(cx, cy + hdr_h, cx + cw, cy + hdr_h);

                fl_push_clip(cx + 3, cy + 1, cw - 6, hdr_h);
                fl_font(FL_HELVETICA_BOLD, 9);
                int badge_tw = static_cast<int>(fl_width(badge_text.c_str()));
                int badge_w = badge_tw + 8;
                int text_x = cx + 4;
                if (cw >= badge_w + 20) {
                    fl_color(badge_bg);
                    fl_rectf(cx + 4, cy + 3, badge_w, 13);
                    fl_color(badge_fg);
                    fl_draw(badge_text.c_str(), cx + 8, cy + 13);
                    text_x = cx + 4 + badge_w + 5;
                }
                fl_font(FL_HELVETICA_BOLD, 10);
                fl_color(title_fg);
                fl_draw(cbox.dir_name.c_str(), text_x, cy + 13);
                fl_pop_clip();
            }
        }
    }

    bool all_thumbs_mode = (treemap_render_style_ == TreemapRenderStyle::ALL_THUMBNAILS);
    bool cushion_mode = (treemap_render_style_ == TreemapRenderStyle::CUSHION_TREEMAP);

    for (const auto& box : layout_->boxes) {
        int draw_x = static_cast<int>(x() + box.x);
        int draw_y = static_cast<int>(y() + box.y);
        int draw_w = static_cast<int>(box.w);
        int draw_h = static_cast<int>(box.h);

        if (draw_w <= 0 || draw_h <= 0) continue;

        bool is_selected = is_image_selected(box.image_index);
        if (!store_.contains(box.image_index)) continue;
        auto& entry = store_.get(box.image_index);

        FileTypeColors::ColorRGB rgb_col = FileTypeColors::get_color_rgb(entry.filepath);
        Fl_Color bg_col = fl_rgb_color(rgb_col.r, rgb_col.g, rgb_col.b);

        // Sub-pixel / tiny tile fast path:
        // In ALL_THUMBNAILS mode align with hierarchy_thumbnail_threshold_ (matching get_visible_boxes())
        // so boxes that will never load thumbnails skip expensive cushion placeholder rendering.
        int min_draw_thresh = all_thumbs_mode
            ? std::max(1, static_cast<int>(hierarchy_thumbnail_threshold_))
            : ((hierarchy_thumbnail_threshold_ <= 1.0) ? 1 : 4);
        if (draw_w < min_draw_thresh || draw_h < min_draw_thresh) {
            if (is_selected) {
                fl_color(fl_rgb_color(60, 160, 255));
                fl_rectf(draw_x, draw_y, std::max(1, draw_w), std::max(1, draw_h));
            } else {
                fl_color(bg_col);
                fl_rectf(draw_x, draw_y, std::max(1, draw_w), std::max(1, draw_h));
            }
            continue;
        }

        const uint8_t* src_thumb = nullptr;
        int src_w = 0, src_h = 0;
        int best_res = 0;

        if (!entry.square_thumb.rgb_data.empty() && entry.square_thumb.width > 0 && entry.square_thumb.height > 0) {
            src_thumb = entry.square_thumb.rgb_data.data();
            src_w = entry.square_thumb.width;
            src_h = entry.square_thumb.height;
            best_res = std::max(src_w, src_h);
        }

        if (entry.best_quality != ThumbQuality::NONE && !entry.scaled.rgb_data.empty() && entry.scaled.width > 0 && entry.scaled.height > 0) {
            int cur_res = std::max(entry.scaled.width, entry.scaled.height);
            if (cur_res > best_res) {
                src_thumb = entry.scaled.rgb_data.data();
                src_w = entry.scaled.width;
                src_h = entry.scaled.height;
                best_res = cur_res;
            }
        }

        if (entry.best_quality != ThumbQuality::NONE && !entry.decoded.rgb_data.empty() && entry.decoded.width > 0 && entry.decoded.height > 0) {
            int cur_res = std::max(entry.decoded.width, entry.decoded.height);
            if (cur_res > best_res) {
                src_thumb = entry.decoded.rgb_data.data();
                src_w = entry.decoded.width;
                src_h = entry.decoded.height;
                best_res = cur_res;
            }
        }

        if (all_thumbs_mode) {
            // ALL_THUMBNAILS Mode: edge-to-edge center-cropped image filling the tile
            if (is_selected) {
                fl_color(fl_rgb_color(60, 160, 255));
                fl_rectf(draw_x - 2, draw_y - 2, draw_w + 4, draw_h + 4);
            }

            if (src_thumb && src_w > 0 && src_h > 0) {
                draw_tmp_buf_.resize(draw_w * draw_h * 3);
                fast_center_crop_scale_image(src_thumb, src_w, src_h,
                                            draw_tmp_buf_.data(), draw_w, draw_h,
                                            x_coords_buf_);

                if (is_selected) {
                    tint_tmp_buf_.resize(draw_w * draw_h * 3);
                    for (size_t i = 0; i < (size_t)draw_w * draw_h; ++i) {
                        uint8_t r = draw_tmp_buf_[i * 3 + 0];
                        uint8_t g = draw_tmp_buf_[i * 3 + 1];
                        uint8_t b = draw_tmp_buf_[i * 3 + 2];
                        tint_tmp_buf_[i * 3 + 0] = static_cast<uint8_t>((r * 3 + 120) / 4);
                        tint_tmp_buf_[i * 3 + 1] = static_cast<uint8_t>((g * 3 + 185) / 4);
                        tint_tmp_buf_[i * 3 + 2] = static_cast<uint8_t>((b * 3 + 255) / 4);
                    }
                    fl_draw_image(tint_tmp_buf_.data(), draw_x, draw_y, draw_w, draw_h, 3, 0);
                } else {
                    fl_draw_image(draw_tmp_buf_.data(), draw_x, draw_y, draw_w, draw_h, 3, 0);
                }
            } else {
                // 3D Cushion placeholder while thumbnail is decoding in background
                cushion_rgb_buf_.resize(draw_w * draw_h * 3);
                render_cushion_shading(cushion_rgb_buf_.data(), draw_w, draw_h,
                                      box.x, box.y,
                                      box.cushion_ax, box.cushion_bx,
                                      box.cushion_ay, box.cushion_by,
                                      rgb_col.r, rgb_col.g, rgb_col.b,
                                      cushion_nx_buf_, cushion_ny_buf_);
                fl_draw_image(cushion_rgb_buf_.data(), draw_x, draw_y, draw_w, draw_h, 3, 0);

                if (draw_w >= 48 && draw_h >= 24) {
                    std::filesystem::path p(entry.filepath);
                    std::string filename = p.filename().string();
                    int font_sz = (draw_w >= 120 && draw_h >= 60) ? 12 : (draw_w < 70 || draw_h < 35) ? 9 : 10;
                    fl_font(FL_HELVETICA_BOLD, font_sz);
                    fl_color(FL_WHITE);
                    fl_draw(filename.c_str(), draw_x + 4, draw_y + 4, draw_w - 8, draw_h - 8, FL_ALIGN_CENTER | FL_ALIGN_WRAP, nullptr, 0);
                } else if (draw_w >= 20 && draw_h >= 14) {
                    std::string cat = FileTypeColors::get_category_name(entry.filepath);
                    fl_font(FL_HELVETICA_BOLD, 8);
                    fl_color(FL_WHITE);
                    fl_draw(cat.c_str(), draw_x, draw_y, draw_w, draw_h, FL_ALIGN_CENTER, nullptr, 0);
                }
            }

            // Clean 1px separator
            fl_color(fl_rgb_color(20, 20, 20));
            fl_rect(draw_x, draw_y, draw_w, draw_h);
        } else {
            // CUSHION_TREEMAP or FILE_TYPE_COLORS Mode
            if (is_selected) {
                fl_color(fl_rgb_color(60, 160, 255));
                fl_rectf(draw_x - 2, draw_y - 2, draw_w + 4, draw_h + 4);
            }

            if (cushion_mode) {
                // 3D Lambertian diffuse cushion shading on accumulated parabolic surface
                cushion_rgb_buf_.resize(draw_w * draw_h * 3);
                render_cushion_shading(cushion_rgb_buf_.data(), draw_w, draw_h,
                                      box.x, box.y,
                                      box.cushion_ax, box.cushion_bx,
                                      box.cushion_ay, box.cushion_by,
                                      rgb_col.r, rgb_col.g, rgb_col.b,
                                      cushion_nx_buf_, cushion_ny_buf_);
                if (is_selected) {
                    for (size_t i = 0; i < (size_t)draw_w * draw_h; ++i) {
                        uint8_t r = cushion_rgb_buf_[i * 3 + 0];
                        uint8_t g = cushion_rgb_buf_[i * 3 + 1];
                        uint8_t b = cushion_rgb_buf_[i * 3 + 2];
                        cushion_rgb_buf_[i * 3 + 0] = static_cast<uint8_t>((r * 3 + 120) / 4);
                        cushion_rgb_buf_[i * 3 + 1] = static_cast<uint8_t>((g * 3 + 185) / 4);
                        cushion_rgb_buf_[i * 3 + 2] = static_cast<uint8_t>((b * 3 + 255) / 4);
                    }
                }
                fl_draw_image(cushion_rgb_buf_.data(), draw_x, draw_y, draw_w, draw_h, 3, 0);
            } else {
                // Flat card background
                fl_color(bg_col);
                fl_rectf(draw_x, draw_y, draw_w, draw_h);
            }

            // 1px subtle dark outline
            fl_color(fl_rgb_color(20, 20, 20));
            fl_rect(draw_x, draw_y, draw_w, draw_h);

            if (draw_w >= 16 && draw_h >= 16) {
                int pad = (draw_w >= 80 && draw_h >= 80) ? 4 : (draw_w >= 36 && draw_h >= 36) ? 2 : 1;
                int inner_w = draw_w - 2 * pad;
                int inner_h = draw_h - 2 * pad;

                const uint8_t* img_data = nullptr;
                int img_w = 0, img_h = 0;

                if (src_thumb && src_w > 0 && src_h > 0) {
                    double ar = entry.aspect_ratio > 0.0 ? entry.aspect_ratio : 1.0;
                    img_w = inner_w;
                    img_h = inner_h;
                    if ((double)inner_w / inner_h > ar) {
                        img_w = std::max(1, static_cast<int>(inner_h * ar));
                    } else {
                        img_h = std::max(1, static_cast<int>(inner_w / ar));
                    }

                    if (img_w > 0 && img_h > 0) {
                        if (src_w == img_w && src_h == img_h) {
                            img_data = src_thumb;
                        } else {
                            draw_tmp_buf_.resize(img_w * img_h * 3);
                            fast_scale_image(src_thumb, src_w, src_h,
                                             draw_tmp_buf_.data(), img_w, img_h,
                                             x_coords_buf_);
                            img_data = draw_tmp_buf_.data();
                        }
                    }
                }

                if (img_data && img_w > 0 && img_h > 0) {
                    int img_x = draw_x + pad + (inner_w - img_w) / 2;
                    int img_y = draw_y + pad + (inner_h - img_h) / 2;

                    if (is_selected) {
                        tint_tmp_buf_.resize(img_w * img_h * 3);
                        for (size_t i = 0; i < (size_t)img_w * img_h; ++i) {
                            uint8_t r = img_data[i * 3 + 0];
                            uint8_t g = img_data[i * 3 + 1];
                            uint8_t b = img_data[i * 3 + 2];
                            tint_tmp_buf_[i * 3 + 0] = static_cast<uint8_t>((r * 3 + 120) / 4);
                            tint_tmp_buf_[i * 3 + 1] = static_cast<uint8_t>((g * 3 + 185) / 4);
                            tint_tmp_buf_[i * 3 + 2] = static_cast<uint8_t>((b * 3 + 255) / 4);
                        }
                        fl_draw_image(tint_tmp_buf_.data(), img_x, img_y, img_w, img_h, 3, 0);
                    } else {
                        fl_draw_image(img_data, img_x, img_y, img_w, img_h, 3, 0);
                    }

                    fl_color(fl_rgb_color(15, 15, 15));
                    fl_rect(img_x, img_y, img_w, img_h);
                } else {
                    if (draw_w >= 48 && draw_h >= 24) {
                        std::filesystem::path p(entry.filepath);
                        std::string filename = p.filename().string();
                        int font_sz = (draw_w >= 120 && draw_h >= 60) ? 12 : (draw_w < 70 || draw_h < 35) ? 9 : 10;
                        fl_font(FL_HELVETICA_BOLD, font_sz);
                        fl_color(FL_WHITE);
                        fl_draw(filename.c_str(), draw_x + 4, draw_y + 4, draw_w - 8, draw_h - 8, FL_ALIGN_CENTER | FL_ALIGN_WRAP, nullptr, 0);
                    }
                }
            } else if (draw_w >= 20 && draw_h >= 14) {
                std::string cat = FileTypeColors::get_category_name(entry.filepath);
                fl_font(FL_HELVETICA_BOLD, 8);
                fl_color(FL_WHITE);
                fl_draw(cat.c_str(), draw_x, draw_y, draw_w, draw_h, FL_ALIGN_CENTER, nullptr, 0);
            }
        }
    }

    fl_pop_clip();
}

void VirtualViewport::resize(int X, int Y, int W, int H) {
    Fl_Widget::resize(X, Y, W, H);
    if (view_mode_ == ViewMode::SINGLE_IMAGE && zoom_ > 0.0f) {
        clamp_pan();
    }
}

void VirtualViewport::get_single_image_dims(float& out_w, float& out_h) const {
    out_w = 0.0f;
    out_h = 0.0f;
    if (tile_manager_ && tile_orig_w_ > 0 && tile_orig_h_ > 0) {
        out_w = static_cast<float>(tile_orig_w_);
        out_h = static_cast<float>(tile_orig_h_);
        return;
    }
    if (full_res_ready_ && full_res_w_ > 0 && full_res_h_ > 0) {
        out_w = static_cast<float>(full_res_w_);
        out_h = static_cast<float>(full_res_h_);
        return;
    }
    if (store_.contains(single_idx_)) {
        const auto& entry = store_.get(single_idx_);
        out_w = static_cast<float>(entry.original_width > 0 ? entry.original_width : entry.scaled.width);
        out_h = static_cast<float>(entry.original_height > 0 ? entry.original_height : entry.scaled.height);
    }
}

void VirtualViewport::clamp_pan() {
    if (zoom_ <= 0.0f) {
        pan_x_ = 0.0f;
        pan_y_ = 0.0f;
        return;
    }
    float img_w = 0.0f, img_h = 0.0f;
    get_single_image_dims(img_w, img_h);
    if (img_w <= 0.0f || img_h <= 0.0f) return;

    const float disp_w = img_w * zoom_;
    const float disp_h = img_h * zoom_;
    if (disp_w <= static_cast<float>(w())) {
        pan_x_ = (static_cast<float>(w()) - disp_w) * 0.5f;
    } else {
        pan_x_ = std::clamp(pan_x_, static_cast<float>(w()) - disp_w, 0.0f);
    }
    if (disp_h <= static_cast<float>(h())) {
        pan_y_ = (static_cast<float>(h()) - disp_h) * 0.5f;
    } else {
        pan_y_ = std::clamp(pan_y_, static_cast<float>(h()) - disp_h, 0.0f);
    }
}

const LayoutEngine::LayoutResult::Box* VirtualViewport::find_box_at(int mx, int my) const {
    if (!layout_ || layout_->boxes.empty()) return nullptr;
    if (layout_->layout_type == LayoutEngine::LayoutType::JUSTIFIED) {
        auto it = std::lower_bound(layout_->boxes.begin(), layout_->boxes.end(), static_cast<double>(my),
            [](const auto& b, double y_pos) {
                return (b.y + b.h) < y_pos;
            });
        for (; it != layout_->boxes.end(); ++it) {
            if (it->y > my) break;
            if (mx >= it->x && mx <= it->x + it->w && my >= it->y && my <= it->y + it->h) {
                return &(*it);
            }
        }
        return nullptr;
    }
    for (const auto& box : layout_->boxes) {
        if (mx >= box.x && mx <= box.x + box.w && my >= box.y && my <= box.y + box.h) {
            return &box;
        }
    }
    return nullptr;
}

int VirtualViewport::handle(int event) {
    if (view_mode_ == ViewMode::SINGLE_IMAGE) {
        switch (event) {
            case FL_FOCUS:
            case FL_UNFOCUS:
                return 1;
            case FL_MOUSEWHEEL: {
                int dy = Fl::event_dy();
                float zoom_factor = (dy < 0) ? 1.1f : 0.9f;
                int mx = Fl::event_x() - x();
                int my = Fl::event_y() - y();

                float img_w = 0.0f, img_h = 0.0f;
                get_single_image_dims(img_w, img_h);
                if (img_w <= 0.0f || img_h <= 0.0f) return 1;

                const float fit_zoom = std::min(static_cast<float>(w()) / img_w,
                                                static_cast<float>(h()) / img_h);
                if (zoom_ == 0.0f) {
                    zoom_ = fit_zoom;
                    pan_x_ = (w() - img_w * zoom_) / 2.0f;
                    pan_y_ = (h() - img_h * zoom_) / 2.0f;
                }

                float old_zoom = zoom_;
                zoom_ *= zoom_factor;

                float min_zoom = std::min(0.1f, fit_zoom);
                zoom_ = std::clamp(zoom_, min_zoom, 16.0f);

                // Adjust pan to keep cursor at same image pixel
                float fx = (mx - pan_x_) / old_zoom;
                float fy = (my - pan_y_) / old_zoom;
                pan_x_ = mx - fx * zoom_;
                pan_y_ = my - fy * zoom_;
                clamp_pan();

                redraw();
                return 1;
            }
            case FL_PUSH:
                take_focus();
                if (Fl::event_button() == FL_RIGHT_MOUSE) {
                    if (on_context_menu) {
                        on_context_menu(Fl::event_x(), Fl::event_y(), get_current_single_image_path(), "");
                    }
                    return 1;
                }
                if (Fl::event_button() == FL_LEFT_MOUSE) {
                    float target_orig_w = 0.0f, target_orig_h = 0.0f;
                    get_single_image_dims(target_orig_w, target_orig_h);
                    MinimapGeometry geom = compute_minimap_geometry(target_orig_w, target_orig_h);
                    int mx = Fl::event_x();
                    int my = Fl::event_y();
                    if (geom.is_valid && mx >= geom.box_x && mx <= geom.box_x + geom.box_w &&
                        my >= geom.box_y && my <= geom.box_y + geom.box_h) {
                        minimap_dragging_ = true;
                        if (zoom_ == 0.0f) {
                            float fit_scale = std::min(static_cast<float>(w()) / target_orig_w,
                                                       static_cast<float>(h()) / target_orig_h);
                            zoom_ = std::max(fit_scale * 2.0f, 1.0f);
                        }
                        float frac_x = std::clamp(static_cast<float>(mx - geom.img_x) / geom.img_w, 0.0f, 1.0f);
                        float frac_y = std::clamp(static_cast<float>(my - geom.img_y) / geom.img_h, 0.0f, 1.0f);
                        pan_x_ = (w() / 2.0f) - frac_x * target_orig_w * zoom_;
                        pan_y_ = (h() / 2.0f) - frac_y * target_orig_h * zoom_;
                        clamp_pan();
                        redraw();
                        return 1;
                    }
                    minimap_dragging_ = false;
                    last_drag_x_ = Fl::event_x();
                    last_drag_y_ = Fl::event_y();
                    return 1;
                }
                return 1;
            case FL_DRAG:
                if (minimap_dragging_) {
                    float target_orig_w = 0.0f, target_orig_h = 0.0f;
                    get_single_image_dims(target_orig_w, target_orig_h);
                    MinimapGeometry geom = compute_minimap_geometry(target_orig_w, target_orig_h);
                    if (geom.is_valid) {
                        int mx = Fl::event_x();
                        int my = Fl::event_y();
                        float frac_x = std::clamp(static_cast<float>(mx - geom.img_x) / geom.img_w, 0.0f, 1.0f);
                        float frac_y = std::clamp(static_cast<float>(my - geom.img_y) / geom.img_h, 0.0f, 1.0f);
                        pan_x_ = (w() / 2.0f) - frac_x * target_orig_w * zoom_;
                        pan_y_ = (h() / 2.0f) - frac_y * target_orig_h * zoom_;
                        clamp_pan();
                        redraw();
                        return 1;
                    }
                } else if (zoom_ != 0.0f) {
                    pan_x_ += (Fl::event_x() - last_drag_x_);
                    pan_y_ += (Fl::event_y() - last_drag_y_);
                    last_drag_x_ = Fl::event_x();
                    last_drag_y_ = Fl::event_y();
                    clamp_pan();
                    redraw();
                    return 1;
                }
                return 1;
            case FL_RELEASE:
                if (minimap_dragging_) {
                    minimap_dragging_ = false;
                    return 1;
                }
                return 1;
            case FL_KEYDOWN:
                if (Fl::event_key() == FL_Escape) {
                    if (on_exit_single_image) on_exit_single_image();
                    return 1;
                } else if (Fl::event_key() == FL_Left) {
                    if (on_navigate_single_image) on_navigate_single_image(-1);
                    return 1;
                } else if (Fl::event_key() == FL_Right) {
                    if (on_navigate_single_image) on_navigate_single_image(1);
                    return 1;
                } else if (is_animated() && Fl::event_key() == ' ') {
                    toggle_animation_play();
                    return 1;
                } else if (is_animated() && Fl::event_key() == ',') {
                    step_animation_frame(-1);
                    return 1;
                } else if (is_animated() && Fl::event_key() == '.') {
                    step_animation_frame(1);
                    return 1;
                }
                return Fl_Widget::handle(event);
            default:
                return Fl_Widget::handle(event);
        }
    } else {
        switch (event) {
            case FL_FOCUS:
            case FL_UNFOCUS:
                return 1;
            case FL_PUSH:
                take_focus();
                if (Fl::event_button() == FL_RIGHT_MOUSE) {
                    std::string hit_image_path;
                    std::string hit_dir_path;
                    if (layout_) {
                        int mx = Fl::event_x() - x();
                        int my = Fl::event_y() - y();
                        if (layout_->layout_type == LayoutEngine::LayoutType::JUSTIFIED) {
                            my += scroll_offset_;
                        }

                        // Check image hit (O(log N) in JUSTIFIED mode)
                        if (const auto* box = find_box_at(mx, my)) {
                            if (store_.contains(box->image_index)) {
                                hit_image_path = store_.get(box->image_index).filepath;
                            }
                        }

                        // Check container hit in hierarchical treemap
                        if (layout_->layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
                            for (auto it = layout_->container_boxes.rbegin(); it != layout_->container_boxes.rend(); ++it) {
                                const auto& cbox = *it;
                                int cx = static_cast<int>(cbox.x);
                                int cy = static_cast<int>(cbox.y);
                                int cw = static_cast<int>(cbox.w);
                                int ch = static_cast<int>(cbox.h);
                                if (mx >= cx && mx <= cx + cw && my >= cy && my <= cy + ch) {
                                    hit_dir_path = cbox.dir_path;
                                    break;
                                }
                            }
                        }
                    }
                    if (on_context_menu) {
                        on_context_menu(Fl::event_x(), Fl::event_y(), hit_image_path, hit_dir_path);
                    }
                    return 1;
                }

                if (layout_) {
                    int mx = Fl::event_x() - x();
                    int my = Fl::event_y() - y();
                    if (layout_->layout_type == LayoutEngine::LayoutType::JUSTIFIED) {
                        my += scroll_offset_;
                    }

                    // In Hierarchical Treemap mode, check if a container header / top parent bar was clicked
                    if (layout_->layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP && on_directory_clicked) {
                        for (auto it = layout_->container_boxes.rbegin(); it != layout_->container_boxes.rend(); ++it) {
                            const auto& cbox = *it;
                            int cx = static_cast<int>(cbox.x);
                            int cy = static_cast<int>(cbox.y);
                            int cw = static_cast<int>(cbox.w);
                            int ch = static_cast<int>(cbox.h);

                            int hdr_h = (cbox.depth == 0) ? ch : 18;
                            if (cbox.depth > 0 && (ch < 36 || cw < 60)) {
                                continue;
                            }

                            if (mx >= cx && mx <= cx + cw && my >= cy && my <= cy + hdr_h) {
                                on_directory_clicked(cbox.dir_path);
                                return 1;
                            }
                        }
                    }

                    if (on_image_clicked) {
                        if (const auto* box = find_box_at(mx, my)) {
                            if (store_.contains(box->image_index)) {
                                const auto& entry = store_.get(box->image_index);
                                const bool ctrl = (Fl::event_state() & FL_CTRL) != 0;
                                const bool shift = (Fl::event_state() & FL_SHIFT) != 0;
                                if (Fl::event_clicks() > 0 && !ctrl && !shift && on_image_double_clicked) {
                                    on_image_double_clicked(entry.filepath);
                                } else if (ctrl) {
                                    toggle_selected_image(box->image_index);
                                    if (on_selection_changed) on_selection_changed();
                                } else if (shift) {
                                    select_range_to(box->image_index);
                                    if (on_selection_changed) on_selection_changed();
                                } else {
                                    on_image_clicked(entry.filepath);
                                }
                            }
                            return 1;
                        }
                        clear_selection();
                        on_image_clicked("");
                        if (on_selection_changed) on_selection_changed();
                    }
                }
                return 1; // Consume clicks so they don't propagate incorrectly
            case FL_MOVE:
                if (layout_ && layout_->layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
                    int mx = Fl::event_x() - x();
                    int my = Fl::event_y() - y();
                    bool over_header = false;
                    for (auto it = layout_->container_boxes.rbegin(); it != layout_->container_boxes.rend(); ++it) {
                        const auto& cbox = *it;
                        int cx = static_cast<int>(cbox.x);
                        int cy = static_cast<int>(cbox.y);
                        int cw = static_cast<int>(cbox.w);
                        int ch = static_cast<int>(cbox.h);

                        int hdr_h = (cbox.depth == 0) ? ch : 18;
                        if (cbox.depth > 0 && (ch < 36 || cw < 60)) continue;

                        if (mx >= cx && mx <= cx + cw && my >= cy && my <= cy + hdr_h) {
                            over_header = true;
                            break;
                        }
                    }
                    if (over_header) {
                        fl_cursor(FL_CURSOR_HAND);
                    } else {
                        fl_cursor(FL_CURSOR_DEFAULT);
                    }
                }
                return 1;
            case FL_KEYDOWN: {
                const int key = Fl::event_key();
                const int mods = Fl::event_state();
                if ((mods & FL_CTRL) && !(mods & FL_ALT)) {
                    if (key == 'a' || key == 'A') {
                        select_all_visible();
                        if (on_selection_changed) on_selection_changed();
                        return 1;
                    }
                    if (key == 'c' || key == 'C') {
                        auto sel = get_selected_images();
                        if (!sel.empty()) {
                            std::string joined;
                            for (size_t i = 0; i < sel.size(); ++i) {
                                if (i > 0) joined += "\n";
                                joined += store_.get(sel[i]).filepath;
                            }
                            Fl::copy(joined.c_str(), static_cast<int>(joined.size()), 1);
                            return 1;
                        }
                    }
                }
                if (!(mods & (FL_CTRL | FL_ALT)) && gallery_key(key, (mods & FL_SHIFT) != 0)) return 1;
                if (key == FL_Escape) {
                    if (on_escape_pressed) {
                        on_escape_pressed();
                        return 1;
                    }
                }
                return Fl_Widget::handle(event);
            }
            case FL_MOUSEWHEEL:
                return 0; 
            default:
                return Fl_Widget::handle(event);
        }
    }
}

void VirtualViewport::enter_single_image(size_t raw_idx) {
    stop_animation();
    view_mode_ = ViewMode::SINGLE_IMAGE;
    single_idx_ = raw_idx;
    zoom_ = 0.0f;
    pan_x_ = 0.0f;
    pan_y_ = 0.0f;
    minimap_dragging_ = false;
    full_res_ready_ = false;
    load_error_.clear();
    std::vector<uint8_t>().swap(full_res_rgb_);
    full_res_w_ = 0;
    full_res_h_ = 0;
    tile_manager_ = nullptr;
    tile_hash_.clear();
    tile_orig_w_ = 0;
    tile_orig_h_ = 0;
    redraw();
}

void VirtualViewport::exit_single_image() {
    stop_animation();
    view_mode_ = ViewMode::GRID;
    minimap_dragging_ = false;
    full_res_ready_ = false;
    load_error_.clear();
    std::vector<uint8_t>().swap(full_res_rgb_);
    full_res_w_ = 0;
    full_res_h_ = 0;
    tile_manager_ = nullptr;
    tile_hash_.clear();
    tile_orig_w_ = 0;
    tile_orig_h_ = 0;
    redraw();
}

std::string VirtualViewport::get_current_single_image_path() const {
    if (view_mode_ == ViewMode::SINGLE_IMAGE && store_.contains(single_idx_)) {
        return store_.get(single_idx_).filepath;
    }
    return "";
}

void VirtualViewport::reset_zoom() {
    zoom_ = 0.0f;
    pan_x_ = 0.0f;
    pan_y_ = 0.0f;
    redraw();
}

void VirtualViewport::zoom_in_center() {
    float target_orig_w = 0.0f, target_orig_h = 0.0f;
    get_single_image_dims(target_orig_w, target_orig_h);
    if (target_orig_w <= 0.0f || target_orig_h <= 0.0f) return;

    float fit_scale = std::min(static_cast<float>(w()) / target_orig_w,
                               static_cast<float>(h()) / target_orig_h);
    float old_zoom = (zoom_ == 0.0f) ? fit_scale : zoom_;
    float new_zoom = std::min(old_zoom * 1.35f, 16.0f);

    float center_x = w() / 2.0f;
    float center_y = h() / 2.0f;
    float fx = (zoom_ == 0.0f) ? (target_orig_w / 2.0f) : (center_x - pan_x_) / old_zoom;
    float fy = (zoom_ == 0.0f) ? (target_orig_h / 2.0f) : (center_y - pan_y_) / old_zoom;

    zoom_ = new_zoom;
    pan_x_ = center_x - fx * zoom_;
    pan_y_ = center_y - fy * zoom_;
    clamp_pan();
    redraw();
}

void VirtualViewport::zoom_out_center() {
    float target_orig_w = 0.0f, target_orig_h = 0.0f;
    get_single_image_dims(target_orig_w, target_orig_h);
    if (target_orig_w <= 0.0f || target_orig_h <= 0.0f) return;

    float fit_scale = std::min(static_cast<float>(w()) / target_orig_w,
                               static_cast<float>(h()) / target_orig_h);
    if (zoom_ == 0.0f || zoom_ <= fit_scale * 1.05f) {
        reset_zoom();
        return;
    }

    float old_zoom = zoom_;
    float new_zoom = old_zoom / 1.35f;
    if (new_zoom <= fit_scale) {
        reset_zoom();
        return;
    }

    float center_x = w() / 2.0f;
    float center_y = h() / 2.0f;
    float fx = (center_x - pan_x_) / old_zoom;
    float fy = (center_y - pan_y_) / old_zoom;

    zoom_ = new_zoom;
    pan_x_ = center_x - fx * zoom_;
    pan_y_ = center_y - fy * zoom_;
    clamp_pan();
    redraw();
}

void VirtualViewport::zoom_actual_size() {
    float target_orig_w = 0.0f, target_orig_h = 0.0f;
    get_single_image_dims(target_orig_w, target_orig_h);
    zoom_ = 1.0f;
    pan_x_ = (w() - target_orig_w) / 2.0f;
    pan_y_ = (h() - target_orig_h) / 2.0f;
    clamp_pan();
    redraw();
}

void VirtualViewport::set_full_res_image(std::vector<uint8_t> rgb, int w, int h) {
    if (view_mode_ != ViewMode::SINGLE_IMAGE) return;
    stop_animation();
    full_res_rgb_ = std::move(rgb);
    full_res_w_ = w;
    full_res_h_ = h;
    full_res_ready_ = true;
    redraw();
}

void VirtualViewport::stop_animation() {
    Fl::remove_timeout(anim_timer_cb, this);
    anim_playing_ = false;
    anim_frame_idx_ = 0;
    std::vector<std::vector<uint8_t>>().swap(anim_frames_);
    std::vector<int>().swap(anim_delays_ms_);
}

void VirtualViewport::show_animation_frame(size_t idx) {
    if (anim_frames_.empty()) return;
    anim_frame_idx_ = idx % anim_frames_.size();
    full_res_rgb_ = anim_frames_[anim_frame_idx_];
    full_res_ready_ = true;
    redraw();
    if (on_animation_state_changed) {
        on_animation_state_changed(anim_frame_idx_, anim_frames_.size(), anim_playing_);
    }
}

void VirtualViewport::anim_timer_cb(void* data) {
    auto* self = static_cast<VirtualViewport*>(data);
    if (!self || !self->anim_playing_ || self->view_mode_ != ViewMode::SINGLE_IMAGE || self->anim_frames_.size() < 2) {
        return;
    }
    self->show_animation_frame((self->anim_frame_idx_ + 1) % self->anim_frames_.size());
    const int delay_ms = (self->anim_frame_idx_ < self->anim_delays_ms_.size())
        ? std::clamp(self->anim_delays_ms_[self->anim_frame_idx_], 20, 10000) : 100;
    Fl::repeat_timeout(static_cast<double>(delay_ms) / 1000.0, anim_timer_cb, self);
}

void VirtualViewport::set_animation_frames(std::vector<std::vector<uint8_t>> frames,
                                           std::vector<int> delays_ms, int w, int h) {
    if (view_mode_ != ViewMode::SINGLE_IMAGE || frames.size() < 2 || w <= 0 || h <= 0) return;
    stop_animation();
    anim_frames_ = std::move(frames);
    anim_delays_ms_ = std::move(delays_ms);
    full_res_w_ = w;
    full_res_h_ = h;
    anim_playing_ = true;
    show_animation_frame(0);
    const int delay_ms = anim_delays_ms_.empty() ? 100 : std::clamp(anim_delays_ms_[0], 20, 10000);
    Fl::add_timeout(static_cast<double>(delay_ms) / 1000.0, anim_timer_cb, this);
}

void VirtualViewport::toggle_animation_play() {
    if (anim_frames_.size() < 2 || view_mode_ != ViewMode::SINGLE_IMAGE) return;
    anim_playing_ = !anim_playing_;
    Fl::remove_timeout(anim_timer_cb, this);
    if (anim_playing_) {
        const int delay_ms = (anim_frame_idx_ < anim_delays_ms_.size())
            ? std::clamp(anim_delays_ms_[anim_frame_idx_], 20, 10000) : 100;
        Fl::add_timeout(static_cast<double>(delay_ms) / 1000.0, anim_timer_cb, this);
    }
    if (on_animation_state_changed) {
        on_animation_state_changed(anim_frame_idx_, anim_frames_.size(), anim_playing_);
    }
}

void VirtualViewport::step_animation_frame(int delta) {
    if (anim_frames_.size() < 2 || view_mode_ != ViewMode::SINGLE_IMAGE) return;
    Fl::remove_timeout(anim_timer_cb, this);
    anim_playing_ = false;
    const size_t n = anim_frames_.size();
    const size_t next = (delta >= 0) ? ((anim_frame_idx_ + 1) % n) : ((anim_frame_idx_ + n - 1) % n);
    show_animation_frame(next);
}

void VirtualViewport::mark_full_res_ready() {
    full_res_ready_ = true;
    redraw();
}

void VirtualViewport::set_tile_manager(TileManager* tm, const std::string& hash, int orig_w, int orig_h) {
    tile_manager_ = tm;
    tile_hash_ = hash;
    tile_orig_w_ = orig_w;
    tile_orig_h_ = orig_h;
}

int VirtualViewport::scroll_to_image(size_t raw_idx) {
    if (!layout_) return scroll_offset_;
    
    for (const auto& box : layout_->boxes) {
        if (box.image_index == raw_idx) {
            // Target offset to center the image vertically
            int target_y = box.y - (h() / 2) + (box.h / 2);
            if (target_y < 0) target_y = 0;
            return target_y;
        }
    }
    return scroll_offset_;
}

void VirtualViewport::draw_single_image() {
    fl_color(FL_BLACK);
    fl_rectf(x(), y(), w(), h());

    int img_w = 0, img_h = 0;
    const uint8_t* img_data = nullptr;

    int orig_w = 0, orig_h = 0;
    if (store_.contains(single_idx_)) {
        const auto& entry = store_.get(single_idx_);
        orig_w = entry.original_width;
        orig_h = entry.original_height;
        if (!full_res_ready_ || full_res_rgb_.empty()) {
            if (!entry.scaled.rgb_data.empty()) {
                img_data = entry.scaled.rgb_data.data();
                img_w = entry.scaled.width;
                img_h = entry.scaled.height;
            }
        }
    }

    if (full_res_ready_ && !full_res_rgb_.empty()) {
        img_w = full_res_w_;
        img_h = full_res_h_;
        img_data = full_res_rgb_.data();
    }

    float target_orig_w = (orig_w > 0) ? static_cast<float>(orig_w) : static_cast<float>(img_w);
    float target_orig_h = (orig_h > 0) ? static_cast<float>(orig_h) : static_cast<float>(img_h);
    if (tile_manager_ && tile_orig_w_ > 0 && tile_orig_h_ > 0) {
        target_orig_w = static_cast<float>(tile_orig_w_);
        target_orig_h = static_cast<float>(tile_orig_h_);
    }

    // Draw base overview / full-res image first (always provides immediate coverage under tiles).
    if (img_data && img_w > 0 && img_h > 0 && target_orig_w > 0.0f && target_orig_h > 0.0f) {
        fl_push_clip(x(), y(), w(), h());

        if (zoom_ == 0.0f) {
            float scale = std::min(static_cast<float>(w()) / target_orig_w,
                                   static_cast<float>(h()) / target_orig_h);
            int draw_w = std::max(1, static_cast<int>(std::round(target_orig_w * scale)));
            int draw_h = std::max(1, static_cast<int>(std::round(target_orig_h * scale)));
            int draw_x = x() + (w() - draw_w) / 2;
            int draw_y = y() + (h() - draw_h) / 2;

            if (draw_w == img_w && draw_h == img_h) {
                fl_draw_image(img_data, draw_x, draw_y, draw_w, draw_h, 3, 0);
            } else if (draw_w > 0 && draw_h > 0) {
                draw_tmp_buf_.resize(static_cast<size_t>(draw_w) * draw_h * 3);
                if (draw_w * 2 < img_w || draw_h * 2 < img_h) {
                    fast_scale_tile(img_data, img_w, img_h,
                                    draw_tmp_buf_.data(), draw_w, draw_h,
                                    x_coords_buf_);
                } else {
                    fast_subrect_scale_image(img_data, img_w, img_h,
                                             0.0, 0.0, 1.0, 1.0,
                                             draw_tmp_buf_.data(), draw_w, draw_h,
                                             x_coords_buf_);
                }
                fl_draw_image(draw_tmp_buf_.data(), draw_x, draw_y, draw_w, draw_h, 3, 0);
            }
        } else {
            // Custom zoom & pan: only resample the visible viewport sub-region.
            int draw_w = static_cast<int>(std::round(target_orig_w * zoom_));
            int draw_h = static_cast<int>(std::round(target_orig_h * zoom_));
            int screen_x = static_cast<int>(std::round(x() + pan_x_));
            int screen_y = static_cast<int>(std::round(y() + pan_y_));

            int clip_x0 = std::max(x(), screen_x);
            int clip_y0 = std::max(y(), screen_y);
            int clip_x1 = std::min(x() + w(), screen_x + draw_w);
            int clip_y1 = std::min(y() + h(), screen_y + draw_h);

            if (clip_x1 > clip_x0 && clip_y1 > clip_y0 && draw_w > 0 && draw_h > 0) {
                int out_w = clip_x1 - clip_x0;
                int out_h = clip_y1 - clip_y0;
                int subx = clip_x0 - screen_x;
                int suby = clip_y0 - screen_y;

                double s0 = static_cast<double>(subx) / draw_w;
                double t0 = static_cast<double>(suby) / draw_h;
                double s1 = static_cast<double>(subx + out_w) / draw_w;
                double t1 = static_cast<double>(suby + out_h) / draw_h;

                draw_tmp_buf_.resize(static_cast<size_t>(out_w) * out_h * 3);
                fast_subrect_scale_image(img_data, img_w, img_h,
                                         s0, t0, s1, t1,
                                         draw_tmp_buf_.data(), out_w, out_h,
                                         x_coords_buf_);
                fl_draw_image(draw_tmp_buf_.data(), clip_x0, clip_y0, out_w, out_h, 3, 0);
            }
        }

        fl_pop_clip();
    }

    // Multi-resolution deep-zoom tile pyramid rendering with viewport clipping & coarse LOD fallback.
    if (tile_manager_ && full_res_ready_ && !tile_hash_.empty() &&
        tile_orig_w_ > 0 && tile_orig_h_ > 0 && zoom_ > 0.0f) {
        const int ts = TileManager::TILE_SIZE;
        const int max_lvl = tile_manager_->max_zoom_level(tile_hash_);
        const int target_lvl = (zoom_ >= 1.0f)
            ? 0
            : std::clamp(static_cast<int>(std::floor(std::log2(1.0 / zoom_))), 0, max_lvl);

        const int lvl_w = TileManager::level_dim(tile_orig_w_, target_lvl);
        const int lvl_h = TileManager::level_dim(tile_orig_h_, target_lvl);
        const double scale_x = (static_cast<double>(tile_orig_w_) * zoom_) / lvl_w;
        const double scale_y = (static_cast<double>(tile_orig_h_) * zoom_) / lvl_h;
        const double scaled_ts_x = ts * scale_x;
        const double scaled_ts_y = ts * scale_y;

        if (scaled_ts_x > 1.0 && scaled_ts_y > 1.0) {
            const int tiles_x = (lvl_w + ts - 1) / ts;
            const int tiles_y = (lvl_h + ts - 1) / ts;
            const int start_tx = std::max(0, static_cast<int>(std::floor(-pan_x_ / scaled_ts_x)));
            const int start_ty = std::max(0, static_cast<int>(std::floor(-pan_y_ / scaled_ts_y)));
            const int end_tx = std::min(tiles_x - 1, static_cast<int>(std::floor((w() - pan_x_) / scaled_ts_x)));
            const int end_ty = std::min(tiles_y - 1, static_cast<int>(std::floor((h() - pan_y_) / scaled_ts_y)));

            const int num_visible = (end_tx >= start_tx && end_ty >= start_ty)
                ? (end_tx - start_tx + 1) * (end_ty - start_ty + 1) : 0;
            const size_t tile_budget = tile_manager_->max_cached_tiles();

            if (num_visible > 0 && static_cast<size_t>(num_visible) <= tile_budget) {
                fl_push_clip(x(), y(), w(), h());

                for (int ty = start_ty; ty <= end_ty; ++ty) {
                    const int expected_th = std::min(ts, lvl_h - ty * ts);
                    const int draw_y = static_cast<int>(std::round(y() + pan_y_ + (ty * ts) * scale_y));
                    const int next_y = static_cast<int>(std::round(y() + pan_y_ + (ty * ts + expected_th) * scale_y));
                    const int cy0 = std::max(y(), draw_y);
                    const int cy1 = std::min(y() + h(), next_y);
                    if (cy1 <= cy0) continue;

                    for (int tx = start_tx; tx <= end_tx; ++tx) {
                        const int expected_tw = std::min(ts, lvl_w - tx * ts);
                        const int draw_x = static_cast<int>(std::round(x() + pan_x_ + (tx * ts) * scale_x));
                        const int next_x = static_cast<int>(std::round(x() + pan_x_ + (tx * ts + expected_tw) * scale_x));
                        const int cx0 = std::max(x(), draw_x);
                        const int cx1 = std::min(x() + w(), next_x);
                        if (cx1 <= cx0) continue;

                        const int out_w = cx1 - cx0;
                        const int out_h = cy1 - cy0;
                        const int full_w = next_x - draw_x;
                        const int full_h = next_y - draw_y;
                        if (full_w <= 0 || full_h <= 0) continue;

                        auto tile = tile_manager_->get_tile(tile_hash_, tx, ty, target_lvl);
                        if (tile && tile->width > 0 && tile->height > 0) {
                            const int tw = tile->width;
                            const int th = tile->height;
                            const int sub_x = cx0 - draw_x;
                            const int sub_y = cy0 - draw_y;
                            if (full_w == tw && full_h == th) {
                                const uint8_t* ptr = tile->rgb.data() +
                                    (static_cast<size_t>(sub_y) * tw + sub_x) * 3;
                                fl_draw_image(ptr, cx0, cy0, out_w, out_h, 3, tw * 3);
                            } else {
                                draw_tmp_buf_.resize(static_cast<size_t>(out_w) * out_h * 3);
                                fast_subrect_tile_scale(
                                    tile->rgb.data(), tw, th,
                                    full_w, full_h, sub_x, sub_y,
                                    draw_tmp_buf_.data(), out_w, out_h,
                                    x_coords_buf_);
                                fl_draw_image(draw_tmp_buf_.data(), cx0, cy0, out_w, out_h, 3, 0);
                            }
                        } else {
                            // Instant coarse LOD fallback from any already-cached coarser pyramid level.
                            for (int fb_lvl = target_lvl + 1; fb_lvl <= max_lvl; ++fb_lvl) {
                                const int shift = fb_lvl - target_lvl;
                                const int fb_tx = tx >> shift;
                                const int fb_ty = ty >> shift;
                                auto fb = tile_manager_->get_cached_tile_only(tile_hash_, fb_tx, fb_ty, fb_lvl);
                                if (!fb || fb->width <= 0 || fb->height <= 0) continue;

                                const int fb_lvl_w = TileManager::level_dim(tile_orig_w_, fb_lvl);
                                const int fb_lvl_h = TileManager::level_dim(tile_orig_h_, fb_lvl);
                                const double fb_scale_x = (static_cast<double>(tile_orig_w_) * zoom_) / fb_lvl_w;
                                const double fb_scale_y = (static_cast<double>(tile_orig_h_) * zoom_) / fb_lvl_h;
                                const double fb_x0 = x() + pan_x_ + (fb_tx * ts) * fb_scale_x;
                                const double fb_y0 = y() + pan_y_ + (fb_ty * ts) * fb_scale_y;
                                const double fb_w = fb->width * fb_scale_x;
                                const double fb_h = fb->height * fb_scale_y;
                                if (fb_w <= 0.0 || fb_h <= 0.0) continue;

                                const double s0 = std::clamp((cx0 - fb_x0) / fb_w, 0.0, 1.0);
                                const double t0 = std::clamp((cy0 - fb_y0) / fb_h, 0.0, 1.0);
                                const double s1 = std::clamp((cx1 - fb_x0) / fb_w, 0.0, 1.0);
                                const double t1 = std::clamp((cy1 - fb_y0) / fb_h, 0.0, 1.0);
                                if (s1 > s0 && t1 > t0) {
                                    draw_tmp_buf_.resize(static_cast<size_t>(out_w) * out_h * 3);
                                    fast_subrect_scale_image(
                                        fb->rgb.data(), fb->width, fb->height,
                                        s0, t0, s1, t1,
                                        draw_tmp_buf_.data(), out_w, out_h,
                                        x_coords_buf_);
                                    fl_draw_image(draw_tmp_buf_.data(), cx0, cy0, out_w, out_h, 3, 0);
                                }
                                break;
                            }
                        }
                    }
                }
                fl_pop_clip();
            }
        }
    }

    // Draw loading overlay or zoom percentage
    fl_font(FL_HELVETICA_BOLD, 14);
    fl_color(FL_WHITE);
    if (!load_error_.empty()) {
        std::string msg = load_error_;
        if (msg.size() > 100) msg = msg.substr(0, 97) + "...";
        msg += " (F5 retries)";
        fl_draw(msg.c_str(), x() + 10, y() + h() - 10);
    } else if (!full_res_ready_ && !tile_manager_) {
        fl_draw("Loading full resolution...", x() + 10, y() + h() - 10);
    } else if (!full_res_ready_ && tile_manager_) {
        fl_draw("Building deep-zoom tiles...", x() + 10, y() + h() - 10);
    } else {
        std::string text = "Zoom: ";
        if (zoom_ == 0.0f) text += "Fit";
        else text += std::to_string(static_cast<int>(std::round(zoom_ * 100.0f))) + "%";
        fl_draw(text.c_str(), x() + 10, y() + h() - 10);
    }

    // Draw minimap / navigator overlay
    if (show_minimap_) {
        draw_minimap(target_orig_w, target_orig_h, img_data, img_w, img_h);
    }
}

VirtualViewport::MinimapGeometry VirtualViewport::compute_minimap_geometry(float target_orig_w, float target_orig_h) const {
    MinimapGeometry geom;
    if (!show_minimap_ || target_orig_w <= 0.0f || target_orig_h <= 0.0f || w() <= 240 || h() <= 180) {
        return geom;
    }

    const int max_box_w = 180;
    const int max_box_h = 140;
    const int pad = 4;
    const int margin = 16;

    float aspect = target_orig_w / target_orig_h;
    int mini_w, mini_h;
    if (aspect >= (float)max_box_w / max_box_h) {
        mini_w = max_box_w;
        mini_h = std::max(1, (int)(max_box_w / aspect));
    } else {
        mini_h = max_box_h;
        mini_w = std::max(1, (int)(max_box_h * aspect));
    }

    geom.img_w = mini_w;
    geom.img_h = mini_h;
    geom.box_w = mini_w + pad * 2;
    geom.box_h = mini_h + pad * 2;
    geom.box_x = x() + w() - geom.box_w - margin;
    geom.box_y = y() + h() - geom.box_h - margin;
    geom.img_x = geom.box_x + pad;
    geom.img_y = geom.box_y + pad;

    if (zoom_ == 0.0f) {
        geom.proxy_x = geom.img_x;
        geom.proxy_y = geom.img_y;
        geom.proxy_w = geom.img_w;
        geom.proxy_h = geom.img_h;
    } else {
        float sub_x0 = -pan_x_ / zoom_;
        float sub_y0 = -pan_y_ / zoom_;
        float sub_x1 = sub_x0 + (float)w() / zoom_;
        float sub_y1 = sub_y0 + (float)h() / zoom_;

        float px0 = geom.img_x + (sub_x0 / target_orig_w) * geom.img_w;
        float py0 = geom.img_y + (sub_y0 / target_orig_h) * geom.img_h;
        float px1 = geom.img_x + (sub_x1 / target_orig_w) * geom.img_w;
        float py1 = geom.img_y + (sub_y1 / target_orig_h) * geom.img_h;

        int cx0 = std::max(geom.img_x, (int)std::floor(px0));
        int cy0 = std::max(geom.img_y, (int)std::floor(py0));
        int cx1 = std::min(geom.img_x + geom.img_w, (int)std::ceil(px1));
        int cy1 = std::min(geom.img_y + geom.img_h, (int)std::ceil(py1));

        geom.proxy_x = cx0;
        geom.proxy_y = cy0;
        geom.proxy_w = std::max(4, cx1 - cx0);
        geom.proxy_h = std::max(4, cy1 - cy0);
    }

    geom.is_valid = true;
    return geom;
}

void VirtualViewport::draw_minimap(float target_orig_w, float target_orig_h, const uint8_t* thumb_data, int thumb_w, int thumb_h) {
    MinimapGeometry geom = compute_minimap_geometry(target_orig_w, target_orig_h);
    if (!geom.is_valid) return;

    // 1. Draw container background (dark slate HUD box)
    fl_color(fl_rgb_color(15, 23, 42)); // Slate 900
    fl_rectf(geom.box_x, geom.box_y, geom.box_w, geom.box_h);

    // 2. Draw thumbnail image
    if (thumb_data && thumb_w > 0 && thumb_h > 0 && geom.img_w > 0 && geom.img_h > 0) {
        tint_tmp_buf_.resize(geom.img_w * geom.img_h * 3);
        fast_scale_image(
            thumb_data, thumb_w, thumb_h,
            tint_tmp_buf_.data(), geom.img_w, geom.img_h,
            x_coords_buf_
        );
        fl_draw_image(tint_tmp_buf_.data(), geom.img_x, geom.img_y, geom.img_w, geom.img_h, 3, 0);
    }

    // 3. Draw container border
    fl_color(fl_rgb_color(71, 85, 105)); // Slate 600
    fl_rect(geom.box_x, geom.box_y, geom.box_w, geom.box_h);

    // 4. Draw Viewport Proxy Box (High-contrast Sky Blue outline with 2px stroke)
    fl_color(fl_rgb_color(56, 189, 248)); // Tailwind Sky-400 (#38BDF8)
    fl_line_style(FL_SOLID, 2);
    fl_rect(geom.proxy_x, geom.proxy_y, geom.proxy_w, geom.proxy_h);
    fl_line_style(0); // Reset line style
}

bool VirtualViewport::gallery_key(int key, bool extend_selection) {
    if (!layout_ || layout_->boxes.empty() || view_mode_ != ViewMode::GRID) return false;
    if (key == FL_Enter || key == FL_KP_Enter || key == ' ') {
        if (store_.contains(selected_idx_) && on_image_double_clicked) on_image_double_clicked(store_.get(selected_idx_).filepath);
        return true;
    }
    if (key != FL_Left && key != FL_Right && key != FL_Up && key != FL_Down && key != FL_Home && key != FL_End) return false;
    const LayoutEngine::LayoutResult::Box* current = nullptr;
    const LayoutEngine::LayoutResult::Box* next = nullptr;
    for (const auto& box : layout_->boxes) {
        if (!store_.contains(box.image_index)) continue;
        if (!next || key == FL_End) next = &box;
        if (box.image_index == selected_idx_) current = &box;
    }
    if (current && key != FL_Home && key != FL_End) {
        next = current;
        double best = 1e300;
        for (const auto& box : layout_->boxes) {
            if (!store_.contains(box.image_index) || box.image_index == selected_idx_) continue;
            const double dx = box.x + box.w / 2 - current->x - current->w / 2;
            const double dy = box.y + box.h / 2 - current->y - current->h / 2;
            const bool horizontal = key == FL_Left || key == FL_Right;
            const double forward = horizontal ? (key == FL_Left ? -dx : dx) : (key == FL_Up ? -dy : dy);
            const double sideways = horizontal ? std::abs(dy) : std::abs(dx);
            const double score = forward * forward + 4 * sideways * sideways;
            if (forward > 0.1 && score < best) { best = score; next = &box; }
        }
    }
    if (next && next->image_index != selected_idx_) {
        const auto id = next->image_index;
        if (extend_selection) {
            select_range_to(id);
            if (on_selection_changed) on_selection_changed();
        } else {
            if (on_image_clicked) on_image_clicked(store_.get(id).filepath);
            set_selected_image(id);
            if (on_selection_changed) on_selection_changed();
        }
        if (layout_->layout_type == LayoutEngine::LayoutType::JUSTIFIED) {
            int offset = scroll_offset_;
            if (next->y < offset) offset = int(next->y);
            else if (next->y + next->h > offset + h()) offset = int(next->y + next->h - h());
            offset = std::clamp(offset, 0, std::max(0, int(layout_->total_height) - h()));
            set_scroll_offset(offset);
            if (on_gallery_scroll) on_gallery_scroll(offset);
        }
    }
    return true;
}
