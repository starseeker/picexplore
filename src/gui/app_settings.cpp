#include "app_settings.h"
#include "../platform.h"
#include "../utils.h"
#include <iostream>
#include <cstdlib>
#include <locale>
#include <vector>

namespace fs = std::filesystem;

std::string AppSettings::get_cache_dir() {
    return get_picexplore_cache_dir(true);
}

std::string AppSettings::get_settings_path() {
    return (fs::path(get_cache_dir()) / "config.json").generic_string();
}

std::string AppSettings::resolve_db_path(const std::string& explicit_db, const std::string& directory) {
    if (!explicit_db.empty()) {
        return explicit_db;
    }

    if (!directory.empty()) {
        std::string canon_dir = directory;
        try {
            canon_dir = fs::canonical(directory).generic_string();
        } catch (...) {}

        fs::path local_db = fs::path(canon_dir) / "images.db";
        if (fs::exists(local_db)) {
            return local_db.generic_string();
        }
    }

    if (directory.empty() && fs::exists("./images.db")) {
        return "./images.db";
    }

    return (fs::path(get_cache_dir()) / "cache.db").generic_string();
}

namespace {
std::string escape_json_string(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out += c; break;
        }
    }
    return out;
}

// Minimal recursive-descent JSON parser for flat top-level settings objects.
// Handles pretty-printed or minified JSON, escaped strings, numbers, booleans,
// null, and cleanly skips unknown nested arrays/objects.
class SimpleJsonObjectParser {
public:
    explicit SimpleJsonObjectParser(const std::string& src) : s_(src) {}

    bool parse(std::vector<std::pair<std::string, std::string>>& out_pairs) {
        skip_ws();
        if (!consume('{')) return false;
        skip_ws();
        if (peek() == '}') { ++pos_; return true; }

        while (pos_ < s_.size()) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!consume(':')) return false;
            skip_ws();

            std::string val;
            if (peek() == '"') {
                if (!parse_string(val)) return false;
                out_pairs.emplace_back(std::move(key), std::move(val));
            } else if (peek() == '{' || peek() == '[') {
                if (!skip_compound()) return false;
            } else {
                if (!parse_primitive(val)) return false;
                out_pairs.emplace_back(std::move(key), std::move(val));
            }

            skip_ws();
            if (peek() == ',') { ++pos_; continue; }
            if (peek() == '}') { ++pos_; return true; }
            return false;
        }
        return false;
    }

private:
    char peek() const { return pos_ < s_.size() ? s_[pos_] : '\0'; }
    bool consume(char ch) {
        if (peek() == ch) { ++pos_; return true; }
        return false;
    }
    void skip_ws() {
        while (pos_ < s_.size()) {
            unsigned char c = static_cast<unsigned char>(s_[pos_]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }
    bool parse_string(std::string& out) {
        if (!consume('"')) return false;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char esc = s_[pos_++];
                switch (esc) {
                    case '"':  out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'b':  out += '\b'; break;
                    case 'f':  out += '\f'; break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    default:   out += esc;  break;
                }
            } else {
                out += c;
            }
        }
        return false;
    }
    bool parse_primitive(std::string& out) {
        const size_t start = pos_;
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                break;
            }
            ++pos_;
        }
        if (pos_ == start) return false;
        out = s_.substr(start, pos_ - start);
        return true;
    }
    bool skip_compound() {
        int depth = 0;
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == '"') {
                std::string dummy;
                if (!parse_string(dummy)) return false;
                continue;
            }
            ++pos_;
            if (c == '{' || c == '[') ++depth;
            else if (c == '}' || c == ']') {
                --depth;
                if (depth == 0) return true;
            }
        }
        return false;
    }

    const std::string& s_;
    size_t pos_ = 0;
};
} // namespace

void AppSettings::load() {
    std::string path = get_settings_path();
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return;

    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::pair<std::string, std::string>> pairs;
    SimpleJsonObjectParser parser(content);
    if (!parser.parse(pairs)) return;

    for (const auto& [key, val] : pairs) {

        if (key == "save_window_size") {
            save_window_size = (val == "true" || val == "1");
        } else if (key == "window_width") {
            try { int w = std::stoi(val); if (w >= 300) window_width = w; } catch (...) {}
        } else if (key == "window_height") {
            try { int h = std::stoi(val); if (h >= 200) window_height = h; } catch (...) {}
        } else if (key == "window_x") {
            try { window_x = std::stoi(val); } catch (...) {}
        } else if (key == "window_y") {
            try { window_y = std::stoi(val); } catch (...) {}
        } else if (key == "hierarchy_thumbnail_threshold") {
            try { double t = std::stod(val); if (t >= 1.0 && t <= 256.0) hierarchy_thumbnail_threshold = t; } catch (...) {}
        } else if (key == "deduplicate_flat_views") {
            deduplicate_flat_views = (val == "true" || val == "1");
        } else if (key == "include_pdfs") {
            include_pdfs = (val == "true" || val == "1");
        } else if (key == "include_office") {
            include_office = (val == "true" || val == "1");
        } else if (key == "include_archives") {
            include_archives = (val == "true" || val == "1");
        } else if (key == "sift_thumbnail_size") {
            try { int s = std::stoi(val); if (s == 128 || s == 256 || s == 512 || s == 1024) sift_thumbnail_size = s; } catch (...) {}
        } else if (key == "default_layout") {
            default_layout = val;
        } else if (key == "default_treemap_metric") {
            default_treemap_metric = val;
        } else if (key == "default_treemap_style") {
            default_treemap_style = val;
        } else if (key == "default_row_height") {
            try { double rh = std::stod(val); if (rh >= 50.0 && rh <= 800.0) default_row_height = rh; } catch (...) {}
        } else if (key == "default_sort_order" || key == "default_sort" || key == "sort_order") {
            if (!val.empty()) default_sort_order = val;
        } else if (key == "info_panel_visible") {
            info_panel_visible = (val == "true" || val == "1");
        } else if (key == "info_panel_width") {
            try { int iw = std::stoi(val); if (iw >= 160 && iw <= 4096) info_panel_width = iw; } catch (...) {}
        } else if (key == "info_panel_font_size") {
            try { int fs = std::stoi(val); if (fs >= 8 && fs <= 48) info_panel_font_size = fs; } catch (...) {}
        } else if (key == "show_minimap") {
            show_minimap = (val == "true" || val == "1");
        } else if (key == "external_editor") {
            external_editor = val;
        } else if (key == "tile_cache_max_mb") {
            try { int mb = std::stoi(val); if (mb >= 0 && mb <= 1048576) tile_cache_max_mb = mb; } catch (...) {}
        }
    }
}

void AppSettings::save() const {
    std::string path = get_settings_path();
    std::string tmp_path = path + ".tmp." + std::to_string(platform::current_process_id());
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        out.imbue(std::locale::classic());

        out << "{\n";
        out << "  \"save_window_size\": " << (save_window_size ? "true" : "false") << ",\n";
        out << "  \"window_width\": " << window_width << ",\n";
        out << "  \"window_height\": " << window_height << ",\n";
        out << "  \"window_x\": " << window_x << ",\n";
        out << "  \"window_y\": " << window_y << ",\n";
        out << "  \"hierarchy_thumbnail_threshold\": " << hierarchy_thumbnail_threshold << ",\n";
        out << "  \"deduplicate_flat_views\": " << (deduplicate_flat_views ? "true" : "false") << ",\n";
        out << "  \"include_pdfs\": " << (include_pdfs ? "true" : "false") << ",\n";
        out << "  \"include_office\": " << (include_office ? "true" : "false") << ",\n";
        out << "  \"include_archives\": " << (include_archives ? "true" : "false") << ",\n";
        out << "  \"sift_thumbnail_size\": " << sift_thumbnail_size << ",\n";
        out << "  \"default_layout\": \"" << escape_json_string(default_layout) << "\",\n";
        out << "  \"default_treemap_metric\": \"" << escape_json_string(default_treemap_metric) << "\",\n";
        out << "  \"default_treemap_style\": \"" << escape_json_string(default_treemap_style) << "\",\n";
        out << "  \"default_row_height\": " << default_row_height << ",\n";
        out << "  \"default_sort_order\": \"" << escape_json_string(default_sort_order) << "\",\n";
        out << "  \"info_panel_visible\": " << (info_panel_visible ? "true" : "false") << ",\n";
        out << "  \"info_panel_width\": " << info_panel_width << ",\n";
        out << "  \"info_panel_font_size\": " << info_panel_font_size << ",\n";
        out << "  \"show_minimap\": " << (show_minimap ? "true" : "false") << ",\n";
        out << "  \"external_editor\": \"" << escape_json_string(external_editor) << "\",\n";
        out << "  \"tile_cache_max_mb\": " << tile_cache_max_mb << "\n";
        out << "}\n";
        out.flush();
        if (!out.good()) {
            std::error_code ec;
            fs::remove(tmp_path, ec);
            return;
        }
    }
    std::error_code ec;
    fs::rename(tmp_path, path, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
    }
}
