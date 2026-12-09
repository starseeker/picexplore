/*
 * pdf.cpp - PDF generation and layout logic for picexplore
 *
 * Copyright (c) 2025-2026 Clifford Yapp
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "pdf.h"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <iostream>
#include <filesystem>
#include <cstring>
#include <thread>
#include <mutex>

#include "stb_image.h"
#include "stb_image_resize2.h"
#include "pdfimg.hpp"
#include "../view_config.h"
#include "../gui/cushion_shading.h"
#include "../gui/file_type_colors.h"

namespace fs = std::filesystem;

namespace {
    // 5x7 minimal bitmap font for container label rendering
    static const uint8_t FONT_5X7[][5] = {
        {0x00, 0x00, 0x00, 0x00, 0x00}, // ' ' (32)
        {0x00, 0x00, 0x5F, 0x00, 0x00}, // '!'
        {0x00, 0x07, 0x00, 0x07, 0x00}, // '"'
        {0x14, 0x7F, 0x14, 0x7F, 0x14}, // '#'
        {0x24, 0x2A, 0x7F, 0x2A, 0x12}, // '$'
        {0x23, 0x13, 0x08, 0x64, 0x62}, // '%'
        {0x36, 0x49, 0x55, 0x22, 0x50}, // '&'
        {0x00, 0x05, 0x03, 0x00, 0x00}, // '\''
        {0x00, 0x1C, 0x22, 0x41, 0x00}, // '('
        {0x00, 0x41, 0x22, 0x1C, 0x00}, // ')'
        {0x14, 0x08, 0x3E, 0x08, 0x14}, // '*'
        {0x08, 0x08, 0x3E, 0x08, 0x08}, // '+'
        {0x00, 0x50, 0x30, 0x00, 0x00}, // ','
        {0x08, 0x08, 0x08, 0x08, 0x08}, // '-'
        {0x00, 0x60, 0x60, 0x00, 0x00}, // '.'
        {0x20, 0x10, 0x08, 0x04, 0x02}, // '/'
        {0x3E, 0x51, 0x49, 0x45, 0x3E}, // '0'
        {0x00, 0x42, 0x7F, 0x40, 0x00}, // '1'
        {0x42, 0x61, 0x51, 0x49, 0x46}, // '2'
        {0x21, 0x41, 0x45, 0x4B, 0x31}, // '3'
        {0x18, 0x14, 0x12, 0x7F, 0x10}, // '4'
        {0x27, 0x45, 0x45, 0x45, 0x39}, // '5'
        {0x3C, 0x4A, 0x49, 0x49, 0x30}, // '6'
        {0x01, 0x71, 0x09, 0x05, 0x03}, // '7'
        {0x36, 0x49, 0x49, 0x49, 0x36}, // '8'
        {0x06, 0x49, 0x49, 0x29, 0x1E}, // '9'
        {0x00, 0x36, 0x36, 0x00, 0x00}, // ':'
        {0x00, 0x56, 0x36, 0x00, 0x00}, // ';'
        {0x08, 0x14, 0x22, 0x41, 0x00}, // '<'
        {0x14, 0x14, 0x14, 0x14, 0x14}, // '='
        {0x00, 0x41, 0x22, 0x14, 0x08}, // '>'
        {0x02, 0x01, 0x51, 0x09, 0x06}, // '?'
        {0x32, 0x49, 0x79, 0x41, 0x3E}, // '@'
        {0x7E, 0x11, 0x11, 0x11, 0x7E}, // 'A'
        {0x7F, 0x49, 0x49, 0x49, 0x36}, // 'B'
        {0x3E, 0x41, 0x41, 0x41, 0x22}, // 'C'
        {0x7F, 0x41, 0x41, 0x22, 0x1C}, // 'D'
        {0x7F, 0x49, 0x49, 0x49, 0x41}, // 'E'
        {0x7F, 0x09, 0x09, 0x09, 0x01}, // 'F'
        {0x3E, 0x41, 0x49, 0x49, 0x7A}, // 'G'
        {0x7F, 0x08, 0x08, 0x08, 0x7F}, // 'H'
        {0x00, 0x41, 0x7F, 0x41, 0x00}, // 'I'
        {0x20, 0x40, 0x41, 0x3F, 0x01}, // 'J'
        {0x7F, 0x08, 0x14, 0x22, 0x41}, // 'K'
        {0x7F, 0x40, 0x40, 0x40, 0x40}, // 'L'
        {0x7F, 0x02, 0x0C, 0x02, 0x7F}, // 'M'
        {0x7F, 0x04, 0x08, 0x10, 0x7F}, // 'N'
        {0x3E, 0x41, 0x41, 0x41, 0x3E}, // 'O'
        {0x7F, 0x09, 0x09, 0x09, 0x06}, // 'P'
        {0x3E, 0x41, 0x51, 0x21, 0x5E}, // 'Q'
        {0x7F, 0x09, 0x19, 0x29, 0x46}, // 'R'
        {0x46, 0x49, 0x49, 0x49, 0x31}, // 'S'
        {0x01, 0x01, 0x7F, 0x01, 0x01}, // 'T'
        {0x3F, 0x40, 0x40, 0x40, 0x3F}, // 'U'
        {0x1F, 0x20, 0x40, 0x20, 0x1F}, // 'V'
        {0x3F, 0x40, 0x38, 0x40, 0x3F}, // 'W'
        {0x63, 0x14, 0x08, 0x14, 0x63}, // 'X'
        {0x07, 0x08, 0x70, 0x08, 0x07}, // 'Y'
        {0x61, 0x51, 0x49, 0x45, 0x43}, // 'Z'
        {0x00, 0x7F, 0x41, 0x41, 0x00}, // '['
        {0x02, 0x04, 0x08, 0x10, 0x20}, // '\'
        {0x00, 0x41, 0x41, 0x7F, 0x00}, // ']'
        {0x04, 0x02, 0x01, 0x02, 0x04}, // '^'
        {0x40, 0x40, 0x40, 0x40, 0x40}, // '_'
    };
}

PDFGenerator::PDFGenerator() {}
PDFGenerator::~PDFGenerator() {}

void PDFGenerator::draw_filled_rect(std::vector<uint8_t>& buffer, int buf_w, int buf_h,
                                    int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b) {
    int x1 = std::clamp(x, 0, buf_w);
    int y1 = std::clamp(y, 0, buf_h);
    int x2 = std::clamp(x + w, 0, buf_w);
    int y2 = std::clamp(y + h, 0, buf_h);

    for (int cy = y1; cy < y2; ++cy) {
        uint8_t* ptr = buffer.data() + (cy * buf_w + x1) * 3;
        for (int cx = x1; cx < x2; ++cx) {
            *ptr++ = r;
            *ptr++ = g;
            *ptr++ = b;
        }
    }
}

void PDFGenerator::draw_rect(std::vector<uint8_t>& buffer, int buf_w, int buf_h,
                             int x, int y, int w, int h, int thickness, uint8_t r, uint8_t g, uint8_t b) {
    if (w <= 0 || h <= 0 || thickness <= 0) return;
    draw_filled_rect(buffer, buf_w, buf_h, x, y, w, thickness, r, g, b);                         // Top
    draw_filled_rect(buffer, buf_w, buf_h, x, y + h - thickness, w, thickness, r, g, b);         // Bottom
    draw_filled_rect(buffer, buf_w, buf_h, x, y, thickness, h, r, g, b);                         // Left
    draw_filled_rect(buffer, buf_w, buf_h, x + w - thickness, y, thickness, h, r, g, b);         // Right
}

void PDFGenerator::draw_cushion(std::vector<uint8_t>& buffer, int buf_w, int buf_h,
                                int x, int y, int w, int h,
                                double layout_x, double layout_y,
                                double layout_w, double layout_h,
                                double ax, double bx, double ay, double by,
                                uint8_t base_r, uint8_t base_g, uint8_t base_b) {
    thread_local std::vector<double> nx_buf;
    thread_local std::vector<double> ny_buf;
    cushion_shading::render_rect(
        buffer.data(), buf_w, buf_h, x, y, w, h,
        layout_x, layout_y, layout_w, layout_h,
        ax, bx, ay, by, base_r, base_g, base_b, nx_buf, ny_buf);
}

void PDFGenerator::draw_text_simple(std::vector<uint8_t>& buffer, int buf_w, int buf_h,
                                    int x, int y, const std::string& text, uint8_t r, uint8_t g, uint8_t b,
                                    int scale, int max_x) {
    if (scale <= 0) scale = 1;
    const int limit_x = (max_x >= 0) ? std::min(buf_w, max_x) : buf_w;
    int cur_x = x;

    for (char c : text) {
        if (cur_x + 5 * scale > limit_x) break;
        char upper = (c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c;
        if (upper < 32 || upper > 95) upper = ' ';
        int idx = upper - 32;

        for (int col = 0; col < 5; ++col) {
            uint8_t line = FONT_5X7[idx][col];
            for (int row = 0; row < 7; ++row) {
                if (line & (1 << row)) {
                    draw_filled_rect(buffer, buf_w, buf_h,
                                     cur_x + col * scale, y + row * scale,
                                     scale, scale, r, g, b);
                }
            }
        }
        cur_x += 6 * scale; // 5 width + 1 spacing
    }
}

std::vector<std::vector<size_t>> PDFGenerator::calculate_justified_pagination(
    const std::vector<std::pair<size_t, double>>& indexed_aspects,
    std::vector<std::vector<Item>>& boxes_per_page,
    const PDFOptions& options)
{
    boxes_per_page.clear();
    std::vector<std::vector<size_t>> indices_per_page;
    if (indexed_aspects.empty()) return indices_per_page;

    LayoutCfg layout_cfg;
    layout_cfg.w = options.layout_width_px();
    layout_cfg.pl = std::max(0, options.pad_left);
    layout_cfg.pr = std::max(0, options.pad_right);
    layout_cfg.pt = 0;
    layout_cfg.pb = 0;
    layout_cfg.sh = layout_cfg.sv = std::max(0, options.margin);
    layout_cfg.rh = std::max(1, options.row_height);
    layout_cfg.tol = 0.25;
    layout_cfg.widows = true;
    layout_cfg.ws = WidowStyle::Left;

    std::vector<Item> items;
    items.reserve(indexed_aspects.size());
    for (const auto& [idx, ar] : indexed_aspects) {
        Item item;
        item.ar = (std::isfinite(ar) && ar > 0.0) ? ar : 1.0;
        items.push_back(item);
    }

    // Single O(N) layout pass, then partition rows cleanly onto pages with preserved vertical margin.
    JustifiedLayout full_layout(items, layout_cfg);
    const auto& all_boxes = full_layout.boxes();
    if (all_boxes.empty()) return indices_per_page;

    const double page_top = static_cast<double>(std::max(0, options.pad_top));
    const double page_bottom = std::max(
        page_top + 1.0,
        static_cast<double>(options.layout_height_px() - std::max(0, options.pad_bottom)));
    const double row_gap = static_cast<double>(std::max(0, options.margin));

    std::vector<Item> page_boxes;
    std::vector<size_t> page_indices;
    double current_y = page_top;

    size_t i = 0;
    while (i < all_boxes.size()) {
        // Collect all items belonging to this row (identical top coordinate within tolerance).
        const double row_t = all_boxes[i].t;
        double row_h = all_boxes[i].h;
        size_t j = i + 1;
        while (j < all_boxes.size() && std::abs(all_boxes[j].t - row_t) < 1e-3) {
            row_h = std::max(row_h, all_boxes[j].h);
            ++j;
        }

        const double next_y = page_boxes.empty() ? page_top : (current_y + row_gap);
        if (!page_boxes.empty() && next_y + row_h > page_bottom) {
            boxes_per_page.push_back(std::move(page_boxes));
            indices_per_page.push_back(std::move(page_indices));
            page_boxes.clear();
            page_indices.clear();
            current_y = page_top;
        }

        const double place_y = page_boxes.empty() ? page_top : (current_y + row_gap);
        for (size_t k = i; k < j; ++k) {
            Item box = all_boxes[k];
            box.t = place_y;
            page_boxes.push_back(box);
            page_indices.push_back(indexed_aspects[k].first);
        }
        current_y = place_y + row_h;
        i = j;
    }

    if (!page_boxes.empty()) {
        boxes_per_page.push_back(std::move(page_boxes));
        indices_per_page.push_back(std::move(page_indices));
    }

    return indices_per_page;
}

LayoutEngine::LayoutResult PDFGenerator::calculate_treemap_layout(
    const ImageStore& store,
    const PDFOptions& options)
{
    LayoutEngine engine;
    const double target_w = options.layout_width_px();
    const double target_h = options.layout_height_px();

    if (options.layout_type == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        std::vector<HierarchicalTreemapItem> hitems;
        hitems.reserve(store.size());

        for (size_t i = 0; i < store.size(); ++i) {
            const auto& entry = store.at_position(i);
            const double weight = view_config::compute_treemap_weight(entry, options.treemap_metric);
            std::string layout_path = entry.filepath;
            const auto vp = parse_virtual_image_path(entry.filepath);
            if (vp.is_virtual && (vp.kind == ContainerKind::OfficeZip || vp.kind == ContainerKind::LegacyDoc)) {
                layout_path = vp.container_path + "/" + fs::path(vp.member_path).filename().string();
            }
            hitems.push_back({entry.index, std::move(layout_path), weight});
        }

        // Scale header height and container margins proportionally to target print DPI.
        const double dpi_scale = std::max(1.0, options.page_dpi / 96.0);
        const double header_h = options.show_container_labels
            ? std::clamp(18.0 * dpi_scale * 0.55, 16.0, 48.0)
            : 0.0;
        const double container_margin = std::clamp(2.5 * dpi_scale * 0.55, 2.0, 8.0);
        const double item_padding = std::clamp(2.0 * dpi_scale * 0.55, 1.5, 6.0);

        return engine.compute_hierarchical_treemap(
            hitems, options.root_directory, options.directory_filter,
            target_w, target_h, item_padding, container_margin, header_h);
    } else {
        auto filtered = store.get_filtered_aspects(options.directory_filter, options.deduplicate_flat_views);
        std::vector<TreemapItem> titems;
        titems.reserve(filtered.size());

        for (const auto& [raw_idx, ar] : filtered) {
            const auto& entry = store.get(raw_idx);
            const double weight = view_config::compute_treemap_weight(entry, options.treemap_metric);
            titems.push_back({entry.index, weight, ar > 0.0 ? ar : 1.0});
        }

        return engine.compute_treemap(titems, target_w, target_h, 2.0);
    }
}

static bool load_entry_cached_rgb(const ImageEntry& entry, DatabaseManager* db,
                                  int min_w, int min_h, bool allow_square_thumb,
                                  std::vector<uint8_t>& raw_rgb, int& img_w, int& img_h,
                                  bool& meets_resolution) {
    raw_rgb.clear();
    img_w = 0;
    img_h = 0;
    meets_resolution = false;

    auto sufficient = [&](int w, int h) -> bool {
        if (w <= 0 || h <= 0) return false;
        if (w >= min_w && h >= min_h) return true;
        if (entry.original_width > 0 && entry.original_height > 0 &&
            w >= entry.original_width && h >= entry.original_height) {
            return true;
        }
        return false;
    };

    // Prefer highest-resolution in-memory buffer first.
    const std::vector<uint8_t>* best_mem_rgb = nullptr;
    int best_mem_w = 0, best_mem_h = 0;
    auto consider = [&](const std::vector<uint8_t>& rgb, int w, int h) {
        if (rgb.empty() || w <= 0 || h <= 0) return;
        if (!best_mem_rgb || std::max(w, h) > std::max(best_mem_w, best_mem_h)) {
            best_mem_rgb = &rgb;
            best_mem_w = w;
            best_mem_h = h;
        }
    };
    consider(entry.decoded.rgb_data, entry.decoded.width, entry.decoded.height);
    consider(entry.scaled.rgb_data, entry.scaled.width, entry.scaled.height);
    if (allow_square_thumb) {
        consider(entry.square_thumb.rgb_data, entry.square_thumb.width, entry.square_thumb.height);
    }

    if (best_mem_rgb) {
        raw_rgb = *best_mem_rgb;
        img_w = best_mem_w;
        img_h = best_mem_h;
        meets_resolution = sufficient(img_w, img_h);
        if (meets_resolution) return true;
    }

    if (db) {
        std::string hash = entry.content_hash;
        if (hash.empty() && !entry.filepath.empty()) {
            db->get_valid_hash_for_path(entry.filepath, hash);
        }
        if (!hash.empty()) {
            std::vector<uint8_t> jpeg_bytes;
            const int candidate_sizes[] = {1024, 512, 256, 128, 64};
            for (int sz : candidate_sizes) {
                if (db->get_thumbnail(hash, std::to_string(sz), jpeg_bytes)) {
                    std::vector<uint8_t> db_rgb;
                    int dw = 0, dh = 0;
                    if (decode_jpeg_memory(jpeg_bytes.data(), jpeg_bytes.size(), db_rgb, dw, dh, false) &&
                        dw > 0 && dh > 0) {
                        if (std::max(dw, dh) > std::max(img_w, img_h)) {
                            raw_rgb = std::move(db_rgb);
                            img_w = dw;
                            img_h = dh;
                            meets_resolution = sufficient(img_w, img_h);
                        }
                        if (meets_resolution) return true;
                    }
                }
            }
        }
    }
    return !raw_rgb.empty();
}

std::vector<uint8_t> PDFGenerator::resize_image_to_fit(const uint8_t* pixels,
                                                       int src_width, int src_height,
                                                       int target_width, int target_height,
                                                       int* out_width, int* out_height) {
    if (out_width) *out_width = 0;
    if (out_height) *out_height = 0;
    if (!pixels || src_width <= 0 || src_height <= 0 || target_width <= 0 || target_height <= 0) {
        return {};
    }

    double scale = std::min(static_cast<double>(target_width) / src_width,
                            static_cast<double>(target_height) / src_height);
    int new_w = std::max(1, static_cast<int>(src_width * scale));
    int new_h = std::max(1, static_cast<int>(src_height * scale));

    std::vector<uint8_t> resized(new_w * new_h * 3);
    if (!stbir_resize_uint8_linear(pixels, src_width, src_height, 0,
                                   resized.data(), new_w, new_h, 0, STBIR_RGB)) {
        return {};
    }
    if (out_width) *out_width = new_w;
    if (out_height) *out_height = new_h;
    return resized;
}

void PDFGenerator::composite_image(std::vector<uint8_t>& page_buffer, int page_width, int page_height,
                                   const std::vector<uint8_t>& image_data, int img_width, int img_height,
                                   int x, int y, int box_width, int box_height) {
    if (image_data.empty() || img_width <= 0 || img_height <= 0) return;
    if (image_data.size() < static_cast<size_t>(img_width) * img_height * 3) return;

    int offset_x = x + (box_width - img_width) / 2;
    int offset_y = y + (box_height - img_height) / 2;

    for (int row = 0; row < img_height; ++row) {
        int page_y = offset_y + row;
        if (page_y < 0 || page_y >= page_height) continue;

        int page_row_start = page_y * page_width * 3;
        int img_row_start = row * img_width * 3;

        for (int col = 0; col < img_width; ++col) {
            int page_x = offset_x + col;
            if (page_x < 0 || page_x >= page_width) continue;

            int page_pixel = page_row_start + page_x * 3;
            int img_pixel = img_row_start + col * 3;

            page_buffer[page_pixel + 0] = image_data[img_pixel + 0];
            page_buffer[page_pixel + 1] = image_data[img_pixel + 1];
            page_buffer[page_pixel + 2] = image_data[img_pixel + 2];
        }
    }
}

std::vector<uint8_t> PDFGenerator::render_preview_page(
    const ImageStore& store,
    const PDFOptions& options,
    size_t page_index,
    int preview_w,
    int preview_h,
    DatabaseManager* db,
    size_t* out_total_pages)
{
    if (out_total_pages) *out_total_pages = 1;
    if (preview_w <= 0 || preview_h <= 0) return {};

    std::vector<uint8_t> preview_buf(static_cast<size_t>(preview_w) * preview_h * 3, 255);

    double page_w_in = options.effective_width_inches();
    double page_h_in = options.effective_height_inches();

    double scale_x = static_cast<double>(preview_w) / (page_w_in * options.page_dpi);
    double scale_y = static_cast<double>(preview_h) / (page_h_in * options.page_dpi);
    double scale = std::min(scale_x, scale_y);

    int margin_px = static_cast<int>(options.page_margin_px() * scale);
    int layout_w = static_cast<int>(options.layout_width_px() * scale);
    int layout_h = static_cast<int>(options.layout_height_px() * scale);

    if (options.layout_type == LayoutEngine::LayoutType::JUSTIFIED) {
        auto filtered = store.get_filtered_aspects(options.directory_filter, options.deduplicate_flat_views);
        std::vector<std::pair<size_t, double>> indexed_aspects;
        indexed_aspects.reserve(filtered.size());
        for (const auto& [raw_idx, raw_ar] : filtered) {
            double ar = (raw_ar > 0.0) ? raw_ar : 1.0;
            indexed_aspects.push_back({raw_idx, ar});
        }

        std::vector<std::vector<Item>> boxes_per_page;
        auto indices_per_page = calculate_justified_pagination(indexed_aspects, boxes_per_page, options);

        const size_t total_pages = std::max<size_t>(1, boxes_per_page.size());
        if (out_total_pages) *out_total_pages = total_pages;
        if (boxes_per_page.empty()) return preview_buf;
        if (page_index >= boxes_per_page.size()) page_index = boxes_per_page.size() - 1;

        const auto& p_boxes = boxes_per_page[page_index];
        const auto& p_indices = indices_per_page[page_index];

        for (size_t i = 0; i < p_boxes.size(); ++i) {
            const auto& box = p_boxes[i];
            size_t store_idx = p_indices[i];

            int bx = margin_px + static_cast<int>(box.l * scale);
            int by = margin_px + static_cast<int>(box.t * scale);
            int bw = std::max(1, static_cast<int>(box.w * scale));
            int bh = std::max(1, static_cast<int>(box.h * scale));

            const auto& entry = store.get(store_idx);
            std::vector<uint8_t> raw_rgb;
            int img_w = 0, img_h = 0;
            bool meets_res = false;
            if (load_entry_cached_rgb(entry, db, bw, bh, false, raw_rgb, img_w, img_h, meets_res)) {
                int rw = 0, rh = 0;
                auto resized = resize_image_to_fit(raw_rgb.data(), img_w, img_h, bw, bh, &rw, &rh);
                composite_image(preview_buf, preview_w, preview_h, resized, rw, rh, bx, by, bw, bh);
            } else {
                draw_filled_rect(preview_buf, preview_w, preview_h, bx, by, bw, bh, 220, 220, 220);
            }
            draw_rect(preview_buf, preview_w, preview_h, bx, by, bw, bh, 1, 200, 200, 200);
        }
    } else {
        // Treemap Preview
        auto layout = calculate_treemap_layout(store, options);

        if (options.treemap_render_style == PDFTreemapRenderStyle::CUSHION_TREEMAP) {
            draw_filled_rect(preview_buf, preview_w, preview_h, margin_px, margin_px, layout_w, layout_h, 20, 20, 20);
        } else if (options.treemap_render_style == PDFTreemapRenderStyle::FILE_TYPE_COLORS) {
            draw_filled_rect(preview_buf, preview_w, preview_h, margin_px, margin_px, layout_w, layout_h, 30, 30, 30);
        }

        // Draw containers
        for (const auto& cbox : layout.container_boxes) {
            int cx = margin_px + static_cast<int>(cbox.x * scale);
            int cy = margin_px + static_cast<int>(cbox.y * scale);
            int cw = std::max(1, static_cast<int>(cbox.w * scale));
            int ch = std::max(1, static_cast<int>(cbox.h * scale));

            draw_rect(preview_buf, preview_w, preview_h, cx, cy, cw, ch, 1, 80, 80, 80);
            if (options.show_container_labels && !cbox.dir_name.empty() && cw > 30 && ch > 15) {
                draw_filled_rect(preview_buf, preview_w, preview_h, cx + 1, cy + 1, cw - 2, 10, 50, 50, 50);
                draw_text_simple(preview_buf, preview_w, preview_h, cx + 3, cy + 2,
                                 cbox.dir_name, 230, 230, 230, 1, cx + cw - 3);
            }
        }

        // Draw leaf boxes
        for (const auto& box : layout.boxes) {
            int bx = margin_px + static_cast<int>(box.x * scale);
            int by = margin_px + static_cast<int>(box.y * scale);
            int bw = std::max(1, static_cast<int>(box.w * scale));
            int bh = std::max(1, static_cast<int>(box.h * scale));

            const auto& entry = store.get(box.image_index);

            if (options.treemap_render_style == PDFTreemapRenderStyle::ALL_THUMBNAILS) {
                std::vector<uint8_t> raw_rgb;
                int img_w = 0, img_h = 0;
                bool meets_res = false;
                if (load_entry_cached_rgb(entry, db, bw, bh, true, raw_rgb, img_w, img_h, meets_res)) {
                    int rw = 0, rh = 0;
                    auto resized = resize_image_to_fit(raw_rgb.data(), img_w, img_h, bw, bh, &rw, &rh);
                    composite_image(preview_buf, preview_w, preview_h, resized, rw, rh, bx, by, bw, bh);
                } else {
                    draw_filled_rect(preview_buf, preview_w, preview_h, bx, by, bw, bh, 200, 200, 200);
                }
            } else if (options.treemap_render_style == PDFTreemapRenderStyle::CUSHION_TREEMAP) {
                auto col = FileTypeColors::get_color_rgb(entry.filepath);
                draw_cushion(preview_buf, preview_w, preview_h, bx, by, bw, bh,
                             box.x, box.y, box.w, box.h,
                             box.cushion_ax, box.cushion_bx, box.cushion_ay, box.cushion_by,
                             col.r, col.g, col.b);
            } else if (options.treemap_render_style == PDFTreemapRenderStyle::FILE_TYPE_COLORS) {
                auto col = FileTypeColors::get_color_rgb(entry.filepath);
                draw_filled_rect(preview_buf, preview_w, preview_h, bx, by, bw, bh,
                                 col.r, col.g, col.b);
            } else {
                draw_filled_rect(preview_buf, preview_w, preview_h, bx, by, bw, bh, 200, 200, 200);
            }
            draw_rect(preview_buf, preview_w, preview_h, bx, by, bw, bh, 1, 40, 40, 40);
        }
    }

    return preview_buf;
}

bool PDFGenerator::generate_from_store(
    const ImageStore& store,
    const std::string& output_path,
    const PDFOptions& options,
    DatabaseManager* db,
    std::function<void(int current_count, int total_count, const std::string& msg)> progress_cb,
    std::atomic<bool>* stop_requested)
{
    if (store.size() == 0) return false;

    const int page_w = options.page_width_px();
    const int page_h = options.page_height_px();
    if (page_w <= 0 || page_h <= 0 || options.exceeds_pixel_limit()) {
        const std::string err = "Page resolution (" + std::to_string(page_w) + "x" + std::to_string(page_h) +
                                ") exceeds the 75 MP raster limit. Lower DPI or choose a smaller paper size.";
        if (progress_cb) progress_cb(0, 0, err);
        std::cerr << "Error: " << err << std::endl;
        return false;
    }

    pdfimg::PDFDocument pdf;
    if (!pdf.open_stream(output_path)) {
        const std::string err = "Could not open PDF output file for writing: " + output_path;
        if (progress_cb) progress_cb(0, 0, err);
        std::cerr << "Error: " << err << std::endl;
        return false;
    }

    const int margin_px = options.page_margin_px();
    const int layout_w = options.layout_width_px();
    const int layout_h = options.layout_height_px();
    const pdfimg::CompressionType pdf_compression =
        (options.compression == PDFCompression::FLATE)
            ? pdfimg::CompressionType::Flate
            : pdfimg::CompressionType::JPEG;

    const int num_threads = WorkPermit::limit();

    if (options.layout_type == LayoutEngine::LayoutType::JUSTIFIED) {
        auto filtered = store.get_filtered_aspects(options.directory_filter, options.deduplicate_flat_views);
        if (progress_cb) {
            progress_cb(0, static_cast<int>(filtered.size()), "Calculating page layout...");
        }

        std::vector<std::pair<size_t, double>> indexed_aspects;
        indexed_aspects.reserve(filtered.size());
        for (const auto& [raw_idx, raw_ar] : filtered) {
            double ar = (raw_ar > 0.0) ? raw_ar : 1.0;
            indexed_aspects.push_back({raw_idx, ar});
        }

        std::vector<std::vector<Item>> boxes_per_page;
        auto indices_per_page = calculate_justified_pagination(indexed_aspects, boxes_per_page, options);

        if (boxes_per_page.empty()) return false;
        int total_pages = static_cast<int>(boxes_per_page.size());
        size_t total_images = indexed_aspects.size();
        std::atomic<size_t> global_rendered_images{0};
        std::mutex progress_mutex;
        std::mutex composite_mutex;

        for (size_t p = 0; p < boxes_per_page.size(); ++p) {
            if (stop_requested && stop_requested->load(std::memory_order_relaxed)) {
                return false;
            }

            std::vector<uint8_t> page_buffer(static_cast<size_t>(page_w) * page_h * 3, 255);
            const auto& p_boxes = boxes_per_page[p];
            const auto& p_indices = indices_per_page[p];
            size_t page_item_count = p_boxes.size();

            int threads_to_use = std::min<int>(num_threads, static_cast<int>(page_item_count));
            if (threads_to_use < 1) threads_to_use = 1;

            std::atomic<bool> thread_cancelled{false};
            std::vector<std::thread> workers;
            workers.reserve(threads_to_use);

            for (int t = 0; t < threads_to_use; ++t) {
                workers.emplace_back([&, t, threads_to_use]() {
                    size_t start_i = (page_item_count * t) / threads_to_use;
                    size_t end_i = (page_item_count * (t + 1)) / threads_to_use;

                    for (size_t i = start_i; i < end_i; ++i) {
                        if ((stop_requested && stop_requested->load(std::memory_order_relaxed)) ||
                            thread_cancelled.load(std::memory_order_relaxed)) {
                            thread_cancelled.store(true, std::memory_order_relaxed);
                            return;
                        }

                        WorkPermit work(stop_requested);
                        if (!work) { thread_cancelled = true; return; }
                        const auto& box = p_boxes[i];
                        size_t store_idx = p_indices[i];
                        const auto& entry = store.get(store_idx);

                        int bx = margin_px + static_cast<int>(box.l);
                        int by = margin_px + static_cast<int>(box.t);
                        int bw = std::max(1, static_cast<int>(box.w));
                        int bh = std::max(1, static_cast<int>(box.h));

                        std::vector<uint8_t> raw_rgb;
                        int img_w = 0, img_h = 0;
                        bool meets_res = false;

                        load_entry_cached_rgb(entry, db, bw, bh, false, raw_rgb, img_w, img_h, meets_res);

                        if (!meets_res) {
                            FileStamp current;
                            if (entry.file_stamp.valid && (!read_file_stamp(entry.filepath, current) || current != entry.file_stamp)) {
                                thread_cancelled = true;
                                return;
                            }
                            auto decoded = decode_image(entry.filepath, std::clamp(bw, 1, 2048), std::clamp(bh, 1, 2048), stop_requested);
                            if (decoded) {
                                img_w = decoded.width;
                                img_h = decoded.height;
                                raw_rgb = std::move(decoded.rgb);
                            }
                        }

                        std::vector<uint8_t> resized;
                        int rw = 0, rh = 0;
                        if (!raw_rgb.empty()) {
                            resized = resize_image_to_fit(raw_rgb.data(), img_w, img_h, bw, bh, &rw, &rh);
                        }

                        {
                            std::lock_guard<std::mutex> lock(composite_mutex);
                            if (!resized.empty()) {
                                composite_image(page_buffer, page_w, page_h, resized, rw, rh, bx, by, bw, bh);
                            } else {
                                draw_filled_rect(page_buffer, page_w, page_h, bx, by, bw, bh, 220, 220, 220);
                            }
                        }

                        size_t cur = ++global_rendered_images;
                        if (progress_cb && (cur % 15 == 0 || cur == total_images)) {
                            std::lock_guard<std::mutex> lock(progress_mutex);
                            std::string msg = "Page " + std::to_string(p + 1) + " of " + std::to_string(total_pages) +
                                              " - Rendering image " + std::to_string(cur) + " of " + std::to_string(total_images) + "...";
                            progress_cb(static_cast<int>(cur), static_cast<int>(total_images), msg);
                        }
                    }
                });
            }

            for (auto& w : workers) {
                if (w.joinable()) w.join();
            }

            if (thread_cancelled.load() || (stop_requested && stop_requested->load(std::memory_order_relaxed))) {
                return false;
            }

            pdf.add_image_page(page_buffer.data(), page_w, page_h, page_w * 3, true,
                               pdf_compression, options.page_dpi, options.jpeg_quality);
        }
    } else {
        // Treemap View
        if (progress_cb) {
            progress_cb(0, static_cast<int>(store.size()), "Calculating Treemap layout for PDF...");
        }

        auto layout = calculate_treemap_layout(store, options);
        std::vector<uint8_t> page_buffer(static_cast<size_t>(page_w) * page_h * 3, 255);

        if (options.treemap_render_style == PDFTreemapRenderStyle::CUSHION_TREEMAP) {
            draw_filled_rect(page_buffer, page_w, page_h, margin_px, margin_px, layout_w, layout_h, 20, 20, 20);
        } else if (options.treemap_render_style == PDFTreemapRenderStyle::FILE_TYPE_COLORS) {
            draw_filled_rect(page_buffer, page_w, page_h, margin_px, margin_px, layout_w, layout_h, 30, 30, 30);
        }

        // Draw containers with DPI-scaled headers and clipped labels
        const double dpi_scale = std::max(1.0, options.page_dpi / 96.0);
        const int border_px = std::clamp(static_cast<int>(std::round(dpi_scale * 0.7)), 1, 4);
        const int banner_h = std::clamp(static_cast<int>(std::round(18.0 * dpi_scale * 0.55)), 16, 46);
        const int font_scale = std::clamp(static_cast<int>(std::round(dpi_scale * 0.65)), 1, 4);
        const int min_label_w = 50 * font_scale;
        const int min_label_h = banner_h + border_px * 2 + 6;

        for (const auto& cbox : layout.container_boxes) {
            int cx = margin_px + static_cast<int>(cbox.x);
            int cy = margin_px + static_cast<int>(cbox.y);
            int cw = static_cast<int>(cbox.w);
            int ch = static_cast<int>(cbox.h);

            draw_rect(page_buffer, page_w, page_h, cx, cy, cw, ch, border_px, 80, 80, 80);
            if (options.show_container_labels && !cbox.dir_name.empty() && cw >= min_label_w && ch >= min_label_h) {
                draw_filled_rect(page_buffer, page_w, page_h,
                                 cx + border_px, cy + border_px,
                                 cw - 2 * border_px, banner_h - border_px,
                                 50, 50, 50);
                int text_y = cy + border_px + std::max(1, (banner_h - border_px - 7 * font_scale) / 2);
                draw_text_simple(page_buffer, page_w, page_h,
                                 cx + border_px + 3 * font_scale, text_y,
                                 cbox.dir_name, 240, 240, 240, font_scale,
                                 cx + cw - border_px - 2);
            }
        }

        size_t total_boxes = layout.boxes.size();
        std::atomic<size_t> global_rendered_boxes{0};
        std::mutex progress_mutex;
        std::mutex composite_mutex;

        int threads_to_use = std::min<int>(num_threads, static_cast<int>(total_boxes));
        if (threads_to_use < 1) threads_to_use = 1;

        std::atomic<bool> thread_cancelled{false};
        std::vector<std::thread> workers;
        workers.reserve(threads_to_use);

        for (int t = 0; t < threads_to_use; ++t) {
            workers.emplace_back([&, t, threads_to_use]() {
                size_t start_i = (total_boxes * t) / threads_to_use;
                size_t end_i = (total_boxes * (t + 1)) / threads_to_use;
                std::vector<uint8_t> tile_buf;

                for (size_t i = start_i; i < end_i; ++i) {
                    if ((stop_requested && stop_requested->load(std::memory_order_relaxed)) ||
                        thread_cancelled.load(std::memory_order_relaxed)) {
                        thread_cancelled.store(true, std::memory_order_relaxed);
                        return;
                    }

                    WorkPermit work(stop_requested);
                    if (!work) { thread_cancelled = true; return; }
                    const auto& box = layout.boxes[i];
                    int bx = margin_px + static_cast<int>(box.x);
                    int by = margin_px + static_cast<int>(box.y);
                    int bw = std::max(1, static_cast<int>(box.w));
                    int bh = std::max(1, static_cast<int>(box.h));

                    const auto& entry = store.get(box.image_index);

                    if (options.treemap_render_style == PDFTreemapRenderStyle::ALL_THUMBNAILS) {
                        std::vector<uint8_t> raw_rgb;
                        int img_w = 0, img_h = 0;
                        bool meets_res = false;

                        if (bw >= 4 && bh >= 4) {
                            load_entry_cached_rgb(entry, db, bw, bh, true, raw_rgb, img_w, img_h, meets_res);

                            if (!meets_res) {
                                FileStamp current;
                                if (entry.file_stamp.valid && (!read_file_stamp(entry.filepath, current) || current != entry.file_stamp)) {
                                    thread_cancelled = true;
                                    return;
                                }
                                auto decoded = decode_image(entry.filepath, std::clamp(bw, 1, 2048), std::clamp(bh, 1, 2048), stop_requested);
                                if (decoded) {
                                    img_w = decoded.width;
                                    img_h = decoded.height;
                                    raw_rgb = std::move(decoded.rgb);
                                }
                            }
                        }

                        std::vector<uint8_t> resized;
                        int rw = 0, rh = 0;
                        if (!raw_rgb.empty() && bw >= 4 && bh >= 4) {
                            resized = resize_image_to_fit(raw_rgb.data(), img_w, img_h, bw, bh, &rw, &rh);
                        }

                        std::lock_guard<std::mutex> lock(composite_mutex);
                        if (!resized.empty()) {
                            composite_image(page_buffer, page_w, page_h, resized, rw, rh, bx, by, bw, bh);
                        } else {
                            draw_filled_rect(page_buffer, page_w, page_h, bx, by, bw, bh, 200, 200, 200);
                        }
                        draw_rect(page_buffer, page_w, page_h, bx, by, bw, bh, 1, 30, 30, 30);
                    } else if (options.treemap_render_style == PDFTreemapRenderStyle::CUSHION_TREEMAP) {
                        auto col = FileTypeColors::get_color_rgb(entry.filepath);
                        tile_buf.resize(static_cast<size_t>(bw) * bh * 3);
                        draw_cushion(tile_buf, bw, bh, 0, 0, bw, bh,
                                     box.x, box.y, box.w, box.h,
                                     box.cushion_ax, box.cushion_bx, box.cushion_ay, box.cushion_by,
                                     col.r, col.g, col.b);
                        std::lock_guard<std::mutex> lock(composite_mutex);
                        composite_image(page_buffer, page_w, page_h, tile_buf, bw, bh, bx, by, bw, bh);
                        draw_rect(page_buffer, page_w, page_h, bx, by, bw, bh, 1, 30, 30, 30);
                    } else if (options.treemap_render_style == PDFTreemapRenderStyle::FILE_TYPE_COLORS) {
                        auto col = FileTypeColors::get_color_rgb(entry.filepath);
                        std::lock_guard<std::mutex> lock(composite_mutex);
                        draw_filled_rect(page_buffer, page_w, page_h, bx, by, bw, bh,
                                         col.r, col.g, col.b);
                        draw_rect(page_buffer, page_w, page_h, bx, by, bw, bh, 1, 30, 30, 30);
                    }

                    size_t cur = ++global_rendered_boxes;
                    if (progress_cb && (cur % 25 == 0 || cur == total_boxes)) {
                        std::lock_guard<std::mutex> lock(progress_mutex);
                        std::string msg = "Rendering tile " + std::to_string(cur) + " of " + std::to_string(total_boxes) + "...";
                        progress_cb(static_cast<int>(cur), static_cast<int>(total_boxes), msg);
                    }
                }
            });
        }

        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }

        if (thread_cancelled.load() || (stop_requested && stop_requested->load(std::memory_order_relaxed))) {
            return false;
        }

        pdf.add_image_page(page_buffer.data(), page_w, page_h, page_w * 3, true,
                           pdf_compression, options.page_dpi, options.jpeg_quality);
    }

    if (progress_cb) {
        progress_cb(1, 1, "Saving PDF document to disk...");
    }

    return pdf.save(output_path);
}

bool PDFGenerator::generate_pdf(const std::vector<ImageInfo>& images, const std::string& output_path,
                                Timer& timer, StatusReporter& reporter, const PDFOptions& options,
                                DatabaseManager* db) {
    if (images.empty()) return false;

    // Convert ImageInfo vector into lightweight ImageStore
    ImageStore store;
    for (size_t i = 0; i < images.size(); ++i) {
        size_t idx = store.add_image(images[i].path, images[i].aspect_ratio,
                                     images[i].orig_width, images[i].orig_height,
                                     images[i].file_size, images[i].file_timestamp);
        store.get(idx).content_hash = images[i].hash;
    }
    store.ensure_duplicate_counts();

    timer.start("PDF Export");
    reporter.update_status("Rendering PDF pages...");

    bool ok = generate_from_store(store, output_path, options, db,
        [&reporter](int curr, int total, const std::string& msg) {
            reporter.set_current_count(curr);
            reporter.set_total_count(total);
            reporter.update_status(msg);
        });

    timer.stop("PDF Export");
    return ok;
}

int run_headless_pdf(const std::string& pdf_path, const std::string& directory,
                     const std::string& db_path, const PDFOptions& options, bool verbose) {
    InputSelection sel;
    sel.root_directory = directory;
    sel.recursive = true;
    sel.explicit_selection = false;
    return run_headless_pdf(pdf_path, sel, db_path, options, verbose);
}

int run_headless_pdf(const std::string& pdf_path, const InputSelection& selection,
                     const std::string& db_path, const PDFOptions& options, bool verbose) {
    if (!selection.error.empty()) {
        std::cerr << "Error: " << selection.error << std::endl;
        return 1;
    }

    Timer timer;
    StatusReporter reporter(10);
    reporter.start();

    DatabaseManager db;
    if (!db.open(db_path)) {
        std::cerr << "Error: Failed to open database: " << db_path << std::endl;
        reporter.stop();
        return 1;
    }

    if (verbose) {
        std::cout << "Using database: " << db_path << std::endl;
    }

    if (selection.explicit_selection) {
        std::cout << "Scanning " << selection.files.size() << " selected file(s)..." << std::endl;
        int processed = db.scan_files_parallel(selection.files, timer, reporter, 0,
                                               selection.include_pdfs, selection.include_office, selection.include_archives);
        if (processed < 0) {
            std::cerr << "Error: Failed to scan selected files" << std::endl;
            reporter.stop();
            return 1;
        }
        std::cout << "Processed " << processed << " images" << std::endl;
    } else if (!selection.root_directory.empty()) {
        if (!fs::exists(selection.root_directory) || !fs::is_directory(selection.root_directory)) {
            std::cerr << "Error: Directory does not exist: " << selection.root_directory << std::endl;
            reporter.stop();
            return 1;
        }
        std::cout << "Scanning directory" << (selection.recursive ? ": " : " (non-recursive): ")
                  << selection.root_directory << std::endl;
        int processed = db.scan_directory_parallel(selection.root_directory, timer, reporter, 0,
                                                   selection.recursive, selection.include_pdfs,
                                                   selection.include_office, selection.include_archives);
        if (processed < 0) {
            std::cerr << "Error: Failed to scan directory" << std::endl;
            reporter.stop();
            return 1;
        }
        std::cout << "Processed " << processed << " images" << std::endl;
    }

    auto container_allowed = [&](const VirtualImagePath& vp) {
        if (!vp.is_virtual) return true;
        if (vp.kind == ContainerKind::Djvu) return true;
        if (vp.kind == ContainerKind::Pdf) return selection.include_pdfs;
        if (vp.kind == ContainerKind::OfficeZip || vp.kind == ContainerKind::LegacyDoc) return selection.include_office;
        if (vp.kind == ContainerKind::Archive) return selection.include_archives;
        return false;
    };

    timer.start("Database Query");
    reporter.update_status("Loading images from database...");
    std::vector<ImageInfo> images;
    if (!selection.root_directory.empty()) {
        auto all_dir = db.get_images_for_directory(selection.root_directory);
        if (selection.explicit_selection) {
            std::unordered_set<std::string> wanted(selection.files.begin(), selection.files.end());
            for (auto& img : all_dir) {
                const std::string norm = normalize_path(img.path);
                const auto vp = parse_virtual_image_path(norm);
                if (!container_allowed(vp)) continue;
                if (wanted.count(norm) || (vp.is_virtual && wanted.count(vp.container_path))) {
                    images.push_back(std::move(img));
                }
            }
        } else if (!selection.recursive) {
            std::string norm_root = normalize_path(selection.root_directory);
            for (auto& img : all_dir) {
                const auto vp = parse_virtual_image_path(img.path);
                if (!container_allowed(vp)) continue;
                const std::string& scope_path = vp.is_virtual ? vp.container_path : img.path;
                if (fs::path(scope_path).parent_path().lexically_normal().generic_string() == norm_root) {
                    images.push_back(std::move(img));
                }
            }
        } else {
            for (auto& img : all_dir) {
                if (!container_allowed(parse_virtual_image_path(img.path))) continue;
                images.push_back(std::move(img));
            }
        }
    } else {
        for (auto& img : db.get_all_images()) {
            if (!container_allowed(parse_virtual_image_path(img.path))) continue;
            images.push_back(std::move(img));
        }
    }
    timer.stop("Database Query");

    if (images.empty()) {
        std::cerr << "Error: No images found in database" << std::endl;
        reporter.stop();
        return 1;
    }

    std::cout << "Generating PDF with " << images.size() << " images: " << pdf_path << std::endl;

    PDFGenerator pdf_gen;
    if (!pdf_gen.generate_pdf(images, pdf_path, timer, reporter, options, &db)) {
        std::cerr << "Error: Failed to generate PDF" << std::endl;
        reporter.stop();
        return 1;
    }

    std::cout << "Successfully generated PDF: " << pdf_path << std::endl;
    reporter.stop();
    timer.print_summary();
    std::cout << "\nPDF export completed successfully!" << std::endl;
    return 0;
}
