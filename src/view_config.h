#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include "gui/image_store.h"
#include "gui/layout_engine.h"

namespace view_config {

inline std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline double compute_treemap_weight(const ImageEntry& entry, LayoutEngine::TreemapMetric metric) {
    switch (metric) {
        case LayoutEngine::TreemapMetric::FILE_SIZE:
            return static_cast<double>(entry.file_size > 0 ? entry.file_size : 1);
        case LayoutEngine::TreemapMetric::PIXEL_AREA: {
            const double w = static_cast<double>(entry.original_width > 0 ? entry.original_width : 1);
            const double h = static_cast<double>(entry.original_height > 0 ? entry.original_height : 1);
            return w * h;
        }
        case LayoutEngine::TreemapMetric::DUPLICATE_COUNT:
            return static_cast<double>(std::max(1, entry.duplicate_count));
        case LayoutEngine::TreemapMetric::EQUAL_SIZE:
            return 1.0;
    }
    return 1.0;
}

inline bool parse_layout_type(const std::string& raw, LayoutEngine::LayoutType& out) {
    const std::string s = to_lower_ascii(raw);
    if (s == "justified" || s == "grid" || s == "justified-grid") {
        out = LayoutEngine::LayoutType::JUSTIFIED;
        return true;
    }
    if (s == "treemap" || s == "flat-treemap" || s == "flat_treemap") {
        out = LayoutEngine::LayoutType::TREEMAP;
        return true;
    }
    if (s == "hierarchical-treemap" || s == "hierarchical_treemap" ||
        s == "hierarchical" || s == "hier" || s == "hier-treemap") {
        out = LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP;
        return true;
    }
    return false;
}

inline bool parse_treemap_metric(const std::string& raw, LayoutEngine::TreemapMetric& out) {
    const std::string s = to_lower_ascii(raw);
    if (s == "file-size" || s == "file_size" || s == "size") {
        out = LayoutEngine::TreemapMetric::FILE_SIZE;
        return true;
    }
    if (s == "pixel-area" || s == "pixel_area" || s == "area" || s == "pixels") {
        out = LayoutEngine::TreemapMetric::PIXEL_AREA;
        return true;
    }
    if (s == "duplicate-count" || s == "duplicate_count" || s == "duplicates" || s == "dupes") {
        out = LayoutEngine::TreemapMetric::DUPLICATE_COUNT;
        return true;
    }
    if (s == "equal-size" || s == "equal_size" || s == "equal") {
        out = LayoutEngine::TreemapMetric::EQUAL_SIZE;
        return true;
    }
    return false;
}

} // namespace view_config
