#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include "layout_engine.h"

// Tracks a cursor- or selection-anchored point across consecutive justified-grid
// zoom steps so zooming row heights keeps the focused photo steady under the cursor.
class ZoomAnchor {
public:
    void invalidate() {
        valid_ = false;
        pending_ = false;
    }

    bool is_valid() const { return valid_; }
    bool is_pending() const { return pending_; }
    size_t image_id() const { return image_id_; }
    double box_frac_y() const { return box_frac_y_; }

    void capture(const LayoutEngine::LayoutResult& layout,
                 int viewport_w, int viewport_h, int scroll_offset,
                 size_t selected_id, int vx, int vy, bool from_cursor) {
        if (layout.layout_type != LayoutEngine::LayoutType::JUSTIFIED || layout.boxes.empty()) {
            invalidate();
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        const bool cursor_in_viewport = (vx >= 0 && vx < viewport_w && vy >= 0 && vy < viewport_h);
        if (!from_cursor || !cursor_in_viewport) {
            vx = viewport_w / 2;
            vy = viewport_h / 2;
        }

        // Reuse the existing anchor during rapid repeated wheel/hotkey notches.
        if (valid_ &&
            from_cursor == last_from_cursor_ &&
            scroll_offset == last_scroll_offset_ &&
            (!from_cursor || (std::abs(vx - last_vx_) <= 4 && std::abs(vy - last_vy_) <= 4))) {
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_time_).count();
            if (pending_ || elapsed_ms < 1500) {
                for (const auto& box : layout.boxes) {
                    if (box.image_index == image_id_) {
                        pending_ = true;
                        last_time_ = now;
                        return;
                    }
                }
            }
        }

        // For non-cursor zoom (keyboard/menu), anchor on the selected image if currently visible.
        if (!from_cursor && selected_id != static_cast<size_t>(-1)) {
            const int view_top = scroll_offset;
            const int view_bot = view_top + viewport_h;
            for (const auto& box : layout.boxes) {
                if (box.image_index == selected_id && box.y + box.h > view_top && box.y < view_bot) {
                    valid_ = true;
                    pending_ = true;
                    image_id_ = selected_id;
                    box_frac_y_ = 0.5;
                    viewport_y_ = std::clamp((box.y + 0.5 * box.h) - view_top,
                                             0.0, static_cast<double>(viewport_h));
                    last_vx_ = vx;
                    last_vy_ = vy;
                    last_scroll_offset_ = scroll_offset;
                    last_from_cursor_ = false;
                    last_time_ = now;
                    return;
                }
            }
        }

        // Otherwise find the nearest box to the cursor in document coordinates.
        const double doc_x = static_cast<double>(vx);
        const double doc_y = static_cast<double>(scroll_offset + vy);
        const LayoutEngine::LayoutResult::Box* best_box = nullptr;
        double best_dy = 1e300;
        double best_dx = 1e300;

        for (const auto& box : layout.boxes) {
            double dy = 0.0;
            if (doc_y < box.y) dy = box.y - doc_y;
            else if (doc_y > box.y + box.h) dy = doc_y - (box.y + box.h);

            double dx = 0.0;
            if (doc_x < box.x) dx = box.x - doc_x;
            else if (doc_x > box.x + box.w) dx = doc_x - (box.x + box.w);

            if (dy + 0.5 < best_dy || (std::abs(dy - best_dy) <= 0.5 && dx < best_dx)) {
                best_dy = dy;
                best_dx = dx;
                best_box = &box;
            }
        }

        if (best_box) {
            valid_ = true;
            pending_ = true;
            image_id_ = best_box->image_index;
            viewport_y_ = static_cast<double>(vy);
            box_frac_y_ = (best_box->h > 0.0)
                ? std::clamp((doc_y - best_box->y) / best_box->h, 0.0, 1.0)
                : 0.5;
            last_vx_ = vx;
            last_vy_ = vy;
            last_scroll_offset_ = scroll_offset;
            last_from_cursor_ = from_cursor;
            last_time_ = now;
        }
    }

    int resolve_scroll(const LayoutEngine::LayoutResult& layout, int current_scroll, int max_scroll) {
        int target_scroll = current_scroll;
        if (pending_ && valid_) {
            for (const auto& box : layout.boxes) {
                if (box.image_index == image_id_) {
                    const double new_doc_y = box.y + box_frac_y_ * box.h;
                    target_scroll = static_cast<int>(std::llround(new_doc_y - viewport_y_));
                    break;
                }
            }
            pending_ = false;
        }
        const int clamped = std::clamp(target_scroll, 0, std::max(0, max_scroll));
        if (valid_) {
            last_scroll_offset_ = clamped;
        }
        return clamped;
    }

private:
    bool valid_ = false;
    bool pending_ = false;
    size_t image_id_ = static_cast<size_t>(-1);
    double box_frac_y_ = 0.5;
    double viewport_y_ = 0.0;
    int last_vx_ = -1;
    int last_vy_ = -1;
    int last_scroll_offset_ = -1;
    bool last_from_cursor_ = false;
    std::chrono::steady_clock::time_point last_time_{};
};
