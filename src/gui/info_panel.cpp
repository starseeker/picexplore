#include "info_panel.h"
#include "../database.h"
#include "../archive_image_provider.h"
#include "../pdf_image_provider.h"
#include "../djvu_image_reader.h"
#include "../platform.h"
#include <FL/Fl.H>
#include <FL/fl_draw.H>
#include <FL/Fl_Button.H>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <sstream>
#include <iomanip>
#include <ctime>
#include <fstream>
#include <filesystem>
#include <cstring>
#include <locale>
#include <zlib.h>
#include "../third_party/TinyEXIF.h"

// ── helpers ────────────────────────────────────────────────────────────────

static constexpr uint32_t MAX_PNG_SPEC_CHUNK = 0x7FFFFFFFU;
static constexpr size_t MAX_PNG_EXIF_BYTES = 8ULL * 1024 * 1024; // 8 MB cap on EXIF/text/decompressed chunks

static std::string format_size(uintmax_t bytes) {
    const char* suffixes[] = {"B", "KB", "MB", "GB"};
    int s = 0;
    double count = static_cast<double>(bytes);
    while (count >= 1024.0 && s < 3) { s++; count /= 1024.0; }
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::fixed << std::setprecision(2) << count << " " << suffixes[s];
    return ss.str();
}

static std::string format_time(uintmax_t t) {
    std::time_t time = static_cast<std::time_t>(t);
    std::tm tm_buf{};
    if (!platform::local_time(time, tm_buf)) return "Unknown";
    char buf[100];
    if (std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_buf))
        return buf;
    return "Unknown";
}

// Helper to read big-endian 32-bit integers for PNG parsing
static bool read_be32(std::ifstream& file, uint32_t& out) {
    uint8_t bytes[4];
    if (!file.read(reinterpret_cast<char*>(bytes), 4)) return false;
    out = (static_cast<uint32_t>(bytes[0]) << 24) |
          (static_cast<uint32_t>(bytes[1]) << 16) |
          (static_cast<uint32_t>(bytes[2]) << 8)  |
          static_cast<uint32_t>(bytes[3]);
    return true;
}

// Helper to decode a hex profile string embedded in tEXt/zTXt chunks
static std::vector<uint8_t> decode_hex_profile(const std::string& text) {
    std::string hex_str;
    hex_str.reserve(text.size());
    for (char c : text) {
        if (std::isxdigit(static_cast<unsigned char>(c))) {
            hex_str.push_back(c);
        }
    }

    auto hex_val = [](char ch) -> uint8_t {
        if (ch >= '0' && ch <= '9') return static_cast<uint8_t>(ch - '0');
        if (ch >= 'a' && ch <= 'f') return static_cast<uint8_t>(10 + (ch - 'a'));
        if (ch >= 'A' && ch <= 'F') return static_cast<uint8_t>(10 + (ch - 'A'));
        return 0;
    };

    const size_t byte_count = hex_str.length() / 2;
    std::vector<uint8_t> payload;
    payload.reserve(byte_count + 6);
    const char header[6] = {'E','x','i','f','\0','\0'};
    payload.insert(payload.end(), header, header + 6);
    for (size_t i = 0; i + 1 < hex_str.length(); i += 2) {
        payload.push_back(static_cast<uint8_t>((hex_val(hex_str[i]) << 4) | hex_val(hex_str[i + 1])));
    }
    return payload;
}

static std::vector<uint8_t> extract_png_exif(std::ifstream& file) {
    uint8_t sig[8];
    if (!file.read(reinterpret_cast<char*>(sig), 8)) return {};

    const uint8_t png_sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (std::memcmp(sig, png_sig, 8) != 0) return {};

    while (file.good()) {
        uint32_t length = 0;
        if (!read_be32(file, length)) break;
        // PNG spec forbids chunk lengths >= 2^31; reject corrupt/malicious lengths cleanly.
        if (length > MAX_PNG_SPEC_CHUNK) break;

        char type[5] = {0};
        if (!file.read(type, 4)) break;

        if (std::memcmp(type, "eXIf", 4) == 0) {
            if (length == 0 || static_cast<size_t>(length) > MAX_PNG_EXIF_BYTES) break;
            std::vector<uint8_t> payload(static_cast<size_t>(length) + 6);
            std::memcpy(payload.data(), "Exif\0\0", 6);
            if (file.read(reinterpret_cast<char*>(payload.data() + 6), static_cast<std::streamsize>(length))) {
                return payload;
            }
            break;
        } else if (std::memcmp(type, "tEXt", 4) == 0 || std::memcmp(type, "zTXt", 4) == 0) {
            if (static_cast<size_t>(length) > MAX_PNG_EXIF_BYTES) {
                file.seekg(static_cast<std::streamoff>(length) + 4, std::ios::cur);
                continue;
            }
            std::vector<uint8_t> chunk_data(length);
            if (length > 0 && file.read(reinterpret_cast<char*>(chunk_data.data()), static_cast<std::streamsize>(length))) {
                size_t null_pos = 0;
                while (null_pos < length && chunk_data[null_pos] != '\0') {
                    null_pos++;
                }

                if (null_pos < length) {
                    std::string keyword(reinterpret_cast<char*>(chunk_data.data()), null_pos);
                    if (keyword == "Raw profile type exif" || keyword == "Raw profile type APP1") {
                        if (type[0] == 't') {
                            std::string text(reinterpret_cast<char*>(chunk_data.data() + null_pos + 1), length - null_pos - 1);
                            return decode_hex_profile(text);
                        } else if (null_pos + 2 < length) { // +1 null, +1 compression method
                            const size_t comp_len = length - null_pos - 2;
                            size_t cap = std::min<size_t>(MAX_PNG_EXIF_BYTES, std::max<size_t>(1024, comp_len * 4 + 1024));
                            std::vector<uint8_t> uncomp(cap);
                            while (true) {
                                uLongf dest_len = static_cast<uLongf>(uncomp.size());
                                int res = uncompress(uncomp.data(), &dest_len,
                                                     chunk_data.data() + null_pos + 2,
                                                     static_cast<uLong>(comp_len));
                                if (res == Z_OK) {
                                    std::string text(reinterpret_cast<char*>(uncomp.data()), dest_len);
                                    return decode_hex_profile(text);
                                } else if (res == Z_BUF_ERROR && uncomp.size() < MAX_PNG_EXIF_BYTES) {
                                    uncomp.resize(std::min<size_t>(MAX_PNG_EXIF_BYTES, uncomp.size() * 2));
                                } else {
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            file.seekg(4, std::ios::cur); // Skip CRC
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        } else {
            file.seekg(static_cast<std::streamoff>(length) + 4, std::ios::cur);
        }
    }
    return {};
}

std::vector<uint8_t> InfoPanel::extract_png_exif_from_file(const std::string& filepath) {
    std::ifstream file(filepath, std::ios::binary);
    if (!file.is_open()) return {};
    return extract_png_exif(file);
}

std::string InfoPanel::format_exposure_time(double seconds) {
    if (!std::isfinite(seconds) || seconds <= 0.0) return "";
    if (seconds >= 1.0) {
        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        if (std::abs(seconds - std::round(seconds)) < 0.05) {
            oss << static_cast<long long>(std::round(seconds)) << "s";
        } else {
            oss << std::fixed << std::setprecision(1) << seconds << "s";
        }
        return oss.str();
    }
    const long long denom = std::max<long long>(1, static_cast<long long>(std::llround(1.0 / seconds)));
    return "1/" + std::to_string(denom) + "s";
}

std::string InfoPanel::pop_utf8_codepoint(const std::string& s) {
    if (s.empty()) return s;
    size_t len = s.size();
    --len;
    while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0) == 0x80) {
        --len;
    }
    return s.substr(0, len);
}

std::string InfoPanel::format_exif_summary(const std::string& filepath) {
    TinyEXIF::EXIFInfo exif;
    bool parsed = false;
    std::ostringstream prefix;
    prefix.imbue(std::locale::classic());

    const auto vp = parse_virtual_image_path(filepath);
    if (vp.is_virtual) {
        if (vp.kind == ContainerKind::Pdf) {
            prefix << "=== Embedded PDF Image ===\n";
            prefix << "Source PDF: " << vp.container_path << "\n";
            prefix << "Page: " << vp.page << "\n";
            if (is_pdf_mosaic_id(vp.obj_num)) {
                prefix << "Mosaic Group: " << (pdf_mosaic_group(vp.obj_num) + 1) << " (reassembled page scan)\n";
            } else {
                prefix << "Object ID: " << vp.obj_num << "\n";
            }

            PdfImageDescriptor desc;
            if (default_pdf_image_provider().probe_image(vp.container_path, vp.obj_num, desc)) {
                prefix << "Codec/Filter: " << (desc.filter.empty() ? "Uncompressed" : desc.filter) << "\n";
                if (!desc.colorspace.empty()) {
                    prefix << "Color Space: " << desc.colorspace << "\n";
                }
                if (desc.bits_per_component > 0) {
                    prefix << "Bits/Component: " << desc.bits_per_component << "\n";
                }
                if (desc.has_smask) {
                    prefix << "Soft Mask (Alpha): Yes\n";
                }
                if (desc.encoded_size > 0) {
                    prefix << "Encoded Stream: " << format_size(desc.encoded_size) << "\n";
                }
                if (desc.ext == "jpg") {
                    auto extracted = default_pdf_image_provider().extract_image(vp.container_path, vp.obj_num);
                    if (extracted && extracted.bytes.size() >= 2 &&
                        extracted.bytes[0] == 0xFF && extracted.bytes[1] == 0xD8) {
                        parsed = (exif.parseFrom(extracted.bytes.data(),
                                                 static_cast<unsigned>(extracted.bytes.size())) == TinyEXIF::PARSE_SUCCESS);
                    }
                }
            }
            prefix << "\n";
        } else if (vp.kind == ContainerKind::MultiTiff) {
            prefix << "=== Multi-Page TIFF Page ===\n";
            prefix << "Source TIFF: " << vp.container_path << "\n";
            prefix << "Page: " << vp.page << "\n\n";
        } else if (vp.kind == ContainerKind::Djvu) {
            prefix << "=== DjVu Document Page ===\n";
            prefix << "Source DjVu: " << vp.container_path << "\n";
            prefix << "Page: " << vp.page << "\n";
            DjvuPageDescriptor desc;
            if (default_djvu_image_provider().probe_page(vp.container_path, vp.page, desc) && desc.encoded_size > 0) {
                prefix << "Page Chunk Size: " << format_size(desc.encoded_size) << "\n";
            }
            prefix << "\n";
        } else {
            const std::string badge = container_badge_label(vp.container_path);
            const char* kind_str = (vp.kind == ContainerKind::OfficeZip || vp.kind == ContainerKind::LegacyDoc)
                ? "Office Document" : "Archive";
            prefix << "=== Embedded " << kind_str << " Image (" << badge << ") ===\n";
            prefix << "Container: " << vp.container_path << "\n";
            prefix << "Member Path: " << vp.member_path << "\n";

            std::vector<uint8_t> bytes;
            if (default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes) && !bytes.empty()) {
                prefix << "Member Size: " << format_size(bytes.size()) << "\n";
                if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xD8) {
                    parsed = (exif.parseFrom(bytes.data(), static_cast<unsigned>(bytes.size())) == TinyEXIF::PARSE_SUCCESS);
                }
            }
            prefix << "\n";
        }
    } else {
        std::ifstream file(filepath, std::ios::binary);
        if (!file.is_open()) return "";

        uint8_t sig[2];
        if (file.read(reinterpret_cast<char*>(sig), 2)) {
            file.seekg(0, std::ios::beg);
            if (sig[0] == 0xFF && sig[1] == 0xD8) {
                parsed = (exif.parseFrom(file) == TinyEXIF::PARSE_SUCCESS);
            } else if (sig[0] == 0x89 && sig[1] == 0x50) {
                std::vector<uint8_t> png_exif_data = extract_png_exif(file);
                if (!png_exif_data.empty()) {
                    parsed = (exif.parseFromEXIFSegment(png_exif_data.data(), png_exif_data.size()) == TinyEXIF::PARSE_SUCCESS);
                }
            }
        }
    }

    if (!parsed) return prefix.str();

    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << prefix.str();
    bool has_exif = false;

    if (!exif.Make.empty() || !exif.Model.empty()) {
        ss << "=== Camera Info ===\n";
        if (!exif.Make.empty())  ss << "Make: "  << exif.Make  << "\n";
        if (!exif.Model.empty()) ss << "Model: " << exif.Model << "\n";
        has_exif = true;
    }

    if (exif.FocalLength > 0 || exif.ExposureTime > 0 ||
        exif.FNumber > 0 || exif.ISOSpeedRatings > 0) {
        ss << "\n=== Exposure ===\n";
        if (exif.FocalLength > 0)
            ss << "Focal Length: " << exif.FocalLength << "mm\n";
        if (exif.ExposureTime > 0)
            ss << "Exposure: " << format_exposure_time(exif.ExposureTime) << "\n";
        if (exif.FNumber > 0)
            ss << "Aperture: f/" << exif.FNumber << "\n";
        if (exif.ISOSpeedRatings > 0)
            ss << "ISO: " << exif.ISOSpeedRatings << "\n";
        has_exif = true;
    }

    if (!exif.DateTimeOriginal.empty()) {
        ss << "\n=== Date/Time ===\n";
        ss << "Original: " << exif.DateTimeOriginal << "\n";
        has_exif = true;
    }

    if (exif.GeoLocation.hasLatLon()) {
        ss << "\n=== Location ===\n";
        ss << "Lat: " << exif.GeoLocation.Latitude  << "\n";
        ss << "Lon: " << exif.GeoLocation.Longitude << "\n";
        has_exif = true;
    }

    if (!has_exif) {
        ss << "No detailed EXIF metadata found.\n";
    }
    return ss.str();
}

// Container for duplicate header + duplicate browser inside Fl_Tile
class DupTileGroup : public Fl_Group {
public:
    DupTileGroup(int X, int Y, int W, int H, const char* L = 0)
        : Fl_Group(X, Y, W, H, L) {}

    void set_children(Fl_Box* header, Fl_Hold_Browser* browser) {
        header_ = header;
        browser_ = browser;
    }

    void set_header_height(int hh) {
        header_h_ = hh;
        layout_children();
    }

    void resize(int X, int Y, int W, int H) override {
        Fl_Group::resize(X, Y, W, H);
        layout_children();
        if (on_resized) on_resized(H);
    }

    void layout_children() {
        if (header_ && browser_) {
            header_->resize(x() + 5, y() + 2, w() - 10, header_h_);
            int bh = std::max(h() - header_h_ - 6, 10);
            browser_->resize(x() + 5, y() + header_h_ + 2, w() - 10, bh);
        }
    }

    void draw() override {
        Fl_Group::draw();
        // Draw a subtle horizontal splitter divider line at the top seam
        fl_color(fl_lighter(FL_DARK2));
        fl_line(x() + 5, y(), x() + w() - 5, y());
    }

    std::function<void(int)> on_resized;

private:
    int header_h_ = 22;
    Fl_Box* header_ = nullptr;
    Fl_Hold_Browser* browser_ = nullptr;
};

// ── construction ───────────────────────────────────────────────────────────

InfoPanel::InfoPanel(int X, int Y, int W, int H, const char* L)
    : Fl_Group(X, Y, W, H, L) {

    box(FL_FLAT_BOX);
    color(FL_DARK2);

    // Breadcrumb strip — initially height 0 (no image selected yet).
    // rebuild_breadcrumb() will size it correctly when an image is clicked.
    breadcrumb_bar_ = new Fl_Group(X, Y, W, 0);
    breadcrumb_bar_->box(FL_FLAT_BOX);
    breadcrumb_bar_->color(fl_darker(FL_DARK2));
    breadcrumb_bar_->end();

    // Tile group allows user-adjustable vertical split between text info and duplicate list
    tile_group_ = new Fl_Tile(X, Y, W, H - ACTION_BTN_H - 10);
    tile_group_->box(FL_FLAT_BOX);
    tile_group_->color(FL_DARK2);

    // Text display occupies the top pane of tile_group_
    text_buffer_  = new Fl_Text_Buffer();
    text_display_ = new Fl_Text_Display(X + 5, Y + 5, W - 10, H - ACTION_BTN_H - 20);
    text_display_->buffer(text_buffer_);
    text_display_->box(FL_FLAT_BOX);
    text_display_->color(FL_DARK2);
    text_display_->textcolor(FL_FOREGROUND_COLOR);
    text_display_->textfont(FL_HELVETICA);
    text_display_->textsize(font_size_);
    text_display_->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);

    text_buffer_->text("No image selected.\nClick an image to view details.");

    // DupTileGroup occupies the bottom pane of tile_group_
    dup_group_ = new DupTileGroup(X, Y + H / 2, W, H / 2);
    dup_group_->box(FL_FLAT_BOX);
    dup_group_->color(FL_DARK2);

    dup_header_ = new Fl_Box(X + 5, Y + H / 2 + 2, W - 10, font_size_ + 10, "Duplicate Copies:");
    dup_header_->box(FL_FLAT_BOX);
    dup_header_->color(FL_DARK2);
    dup_header_->labelcolor(fl_rgb_color(220, 220, 220));
    dup_header_->labelsize(font_size_);
    dup_header_->labelfont(FL_HELVETICA_BOLD);
    dup_header_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

    dup_browser_ = new Fl_Hold_Browser(X + 5, Y + H / 2 + font_size_ + 12, W - 10, 100);
    dup_browser_->box(FL_FLAT_BOX);
    dup_browser_->color(fl_darker(FL_DARK2));
    dup_browser_->textcolor(FL_FOREGROUND_COLOR);
    dup_browser_->textfont(FL_HELVETICA);
    dup_browser_->textsize(font_size_);
    dup_browser_->selection_color(fl_rgb_color(60, 160, 255));
    dup_browser_->scrollbar.box(FL_FLAT_BOX);
    dup_browser_->scrollbar.color(fl_rgb_color(32, 32, 32));
    dup_browser_->scrollbar.selection_color(fl_rgb_color(70, 70, 70));
    dup_browser_->scrollbar.labelcolor(fl_rgb_color(210, 210, 210));
    dup_browser_->callback([](Fl_Widget* w, void* ud) {
        auto* panel = static_cast<InfoPanel*>(ud);
        int val = panel->dup_browser_->value();
        if (val > 0 && val <= static_cast<int>(panel->current_duplicates_.size())) {
            const std::string& path = panel->current_duplicates_[val - 1];
            if (Fl::event_clicks() > 0 && panel->on_duplicate_double_clicked) {
                panel->on_duplicate_double_clicked(path);
            } else if (panel->on_duplicate_clicked) {
                panel->on_duplicate_clicked(path);
            }
        }
    }, this);

    dup_group_->set_children(dup_header_, dup_browser_);
    dup_group_->on_resized = [this](int h) {
        if (!updating_layout_ && !current_duplicates_.empty() && dup_group_ && dup_group_->visible()) {
            user_dup_height_ = h;
        }
    };
    dup_group_->end();
    dup_group_->hide();

    tile_group_->end();

    action_btn_ = new Fl_Button(X + 5, Y + H - ACTION_BTN_H - 5, W - 10, ACTION_BTN_H, "Scroll to Image");
    action_btn_->hide();
    action_btn_->callback([](Fl_Widget* w, void* ud) {
        auto* panel = static_cast<InfoPanel*>(ud);
        if (panel->is_single_image_mode_) {
            if (panel->on_exit_image_view) panel->on_exit_image_view();
        } else {
            if (panel->on_scroll_to_image) panel->on_scroll_to_image(panel->current_filepath_);
        }
    }, this);

    end();

    exif_worker_ = std::thread(&InfoPanel::exif_worker_loop, this);
}

InfoPanel::~InfoPanel() {
    {
        std::lock_guard<std::mutex> lock(exif_mutex_);
        exif_stop_ = true;
    }
    exif_cv_.notify_all();
    if (exif_worker_.joinable()) {
        exif_worker_.join();
    }

    clear_breadcrumb();
    if (text_display_) {
        text_display_->buffer(nullptr);
    }
    delete text_buffer_;
    text_buffer_ = nullptr;
}

void InfoPanel::exif_worker_loop() {
    DatabaseManager worker_db;
    std::string opened_db_path;
    std::string cached_exif_path;
    std::string cached_exif_summary;

    while (true) {
        uint64_t seq = 0;
        std::string path, hash, db_path;
        std::vector<std::string> candidates;
        {
            std::unique_lock<std::mutex> lock(exif_mutex_);
            exif_cv_.wait(lock, [this] { return exif_stop_ || exif_has_req_; });
            if (exif_stop_) return;
            seq = exif_req_seq_;
            path = exif_req_path_;
            hash = exif_req_hash_;
            db_path = exif_req_db_path_;
            candidates = exif_req_candidates_;
            exif_has_req_ = false;
        }

        std::string summary;
        if (path == cached_exif_path) {
            summary = cached_exif_summary;
        } else {
            summary = format_exif_summary(path);
            cached_exif_path = path;
            cached_exif_summary = summary;
        }

        // Reconcile and validate duplicate copies against LMDB off the UI thread.
        std::vector<std::string> verified_dups;
        bool has_verified_dups = false;
        if (!db_path.empty()) {
            if (opened_db_path != db_path) {
                worker_db.close();
                opened_db_path.clear();
                if (worker_db.open(db_path)) {
                    opened_db_path = db_path;
                }
            }
            if (worker_db.is_open()) {
                if (hash.empty()) {
                    worker_db.get_valid_hash_for_path(path, hash);
                }
                if (!hash.empty()) {
                    std::set<std::string> all_candidates(candidates.begin(), candidates.end());
                    auto db_paths = worker_db.get_paths_for_hash(hash);
                    for (const auto& p : db_paths) all_candidates.insert(p);
                    all_candidates.erase(path);

                    for (const auto& candidate : all_candidates) {
                        std::string current_hash;
                        if (worker_db.get_valid_hash_for_path(candidate, current_hash) && current_hash == hash) {
                            verified_dups.push_back(candidate);
                        }
                    }
                    std::sort(verified_dups.begin(), verified_dups.end());
                    has_verified_dups = true;
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(exif_mutex_);
            if (exif_stop_) return;
            if (!exif_has_req_ && seq == exif_req_seq_) {
                exif_ready_seq_ = seq;
                exif_ready_path_ = std::move(path);
                exif_ready_text_ = std::move(summary);
                exif_ready_duplicates_ = std::move(verified_dups);
                exif_ready_has_duplicates_ = has_verified_dups;
                exif_has_ready_ = true;
            }
        }
        Fl::awake();
    }
}

// ── layout ─────────────────────────────────────────────────────────────────

void InfoPanel::resize(int X, int Y, int W, int H) {
    Fl_Group::resize(X, Y, W, H);
    // rebuild_breadcrumb() reflows the breadcrumb for the new width / height
    // and resizes both breadcrumb_bar_ and text_display_ itself.
    if (visible()) {
        rebuild_breadcrumb();
    }
}

void InfoPanel::show() {
    Fl_Group::show();
    if (breadcrumb_bar_) breadcrumb_bar_->show();
    if (tile_group_) tile_group_->show();
    if (text_display_) text_display_->show();
    rebuild_breadcrumb();
    update_action_button();
}

void InfoPanel::hide() {
    Fl_Group::hide();
    if (breadcrumb_bar_) breadcrumb_bar_->hide();
    if (tile_group_) tile_group_->hide();
    if (text_display_) text_display_->hide();
    if (dup_group_) dup_group_->hide();
    if (action_btn_) action_btn_->hide();
}

// ── public API ─────────────────────────────────────────────────────────────

void InfoPanel::set_font_size(int size) {
    font_size_ = size;
    text_display_->textsize(size);
    if (dup_header_) dup_header_->labelsize(size);
    if (dup_browser_) dup_browser_->textsize(size);
    if (dup_group_) dup_group_->set_header_height(size + 10);
    // Reflow the breadcrumb — row height and label widths both depend on font size.
    if (visible()) {
        rebuild_breadcrumb();
    }
}

void InfoPanel::set_root_dir(const std::string& root) {
    root_dir_ = root;
    while (root_dir_.size() > 1 && root_dir_.back() == '/')
        root_dir_.pop_back();
}

void InfoPanel::set_database_path(const std::string& db_path) {
    db_path_ = db_path;
}

void InfoPanel::set_single_image_mode(bool single_image) {
    is_single_image_mode_ = single_image;
    if (visible()) {
        update_action_button();
    }
}

void InfoPanel::update_action_button() {
    if (!visible()) {
        if (action_btn_) action_btn_->hide();
        return;
    }

    int panel_x = x(), panel_y = y(), panel_w = w(), panel_h = h();
    if (is_single_image_mode_) {
        action_btn_->copy_label("Exit Image View");
        action_btn_->show();
        action_btn_->resize(panel_x + 5, panel_y + panel_h - ACTION_BTN_H - 5, panel_w - 10, ACTION_BTN_H);
    } else {
        action_btn_->copy_label("Scroll to Image");
        if (current_filepath_.empty() || root_dir_.empty()) {
            action_btn_->hide();
        } else {
            action_btn_->show();
            action_btn_->resize(panel_x + 5, panel_y + panel_h - ACTION_BTN_H - 5, panel_w - 10, ACTION_BTN_H);
        }
    }

    int tile_y = panel_y + crumb_h_;
    int text_bottom_margin = action_btn_->visible() ? ACTION_BTN_H + 10 : 5;
    int total_avail_h = std::max(panel_h - crumb_h_ - text_bottom_margin, 1);

    updating_layout_ = true;
    tile_group_->resize(panel_x, tile_y, panel_w, total_avail_h);

    if (current_duplicates_.empty() || !dup_group_ || !dup_browser_ || !dup_header_) {
        if (dup_group_) dup_group_->hide();
        text_display_->resize(panel_x + 5, tile_y + 5, panel_w - 10, std::max(total_avail_h - 10, 1));
        tile_group_->init_sizes();
    } else {
        dup_group_->show();
        int header_h = font_size_ + 10;
        dup_group_->set_header_height(header_h);

        int dup_h = user_dup_height_ > 0 ? user_dup_height_ : (total_avail_h * 35 / 100);
        int min_dup_h = header_h + 30;
        int min_td_h = 60;
        dup_h = std::clamp(dup_h, min_dup_h, std::max(min_dup_h, total_avail_h - min_td_h));
        int td_h = std::max(total_avail_h - dup_h, min_td_h);

        text_display_->resize(panel_x + 5, tile_y + 5, panel_w - 10, td_h - 5);
        dup_group_->resize(panel_x, tile_y + td_h, panel_w, dup_h);
        tile_group_->init_sizes();
    }
    updating_layout_ = false;

    action_btn_->redraw();
    tile_group_->redraw();
}

void InfoPanel::clear_info() {
    current_filepath_.clear();
    base_info_prefix_.clear();
    current_duplicates_.clear();
    {
        std::lock_guard<std::mutex> lock(exif_mutex_);
        ++exif_seq_;
        exif_has_req_ = false;
        exif_has_ready_ = false;
    }
    if (dup_browser_) dup_browser_->clear();
    clear_breadcrumb();
    text_buffer_->text("No image selected.\nClick an image to view details.");
    if (visible()) {
        update_action_button();
    }
}

// ── breadcrumb ─────────────────────────────────────────────────────────────

// Free heap-allocated CrumbData* from every child that has one, then clear
// the group.  We collect the pointers first, then call clear() to destroy
// the widgets (which kills FLTK's tooltip reference), then delete the data —
// so the tooltip const char* is never dangling while a widget still exists.
void InfoPanel::clear_breadcrumb() {
    std::vector<CrumbData*> to_delete;
    for (int i = 0; i < breadcrumb_bar_->children(); ++i) {
        if (void* ud = breadcrumb_bar_->child(i)->user_data())
            to_delete.push_back(static_cast<CrumbData*>(ud));
    }
    breadcrumb_bar_->clear();   // destroys widgets — tooltip pointers now stale but unreachable
    breadcrumb_bar_->redraw();
    for (CrumbData* d : to_delete) delete d;  // safe to free now
}

void InfoPanel::rebuild_breadcrumb() {
    clear_breadcrumb();

    int panel_x = x(), panel_y = y(), panel_w = w();

    if (current_filepath_.empty() || root_dir_.empty()) {
        // No breadcrumb — text display fills the whole panel.
        crumb_h_ = 0;
        breadcrumb_bar_->resize(panel_x, panel_y, panel_w, 0);
        update_action_button();
        return;
    }

    // ── build segment list ────────────────────────────────────────────────
    namespace fs = std::filesystem;

    fs::path root(root_dir_);
    fs::path file(current_filepath_);

    std::vector<std::pair<std::string, std::string>> segments; // {label, abs_path}
    {
        fs::path fp_parent = file.parent_path();
        std::vector<fs::path> chain;
        fs::path cur = fp_parent;
        while (true) {
            chain.push_back(cur);
            if (cur == root || cur == root.parent_path() || cur == cur.parent_path())
                break;
            cur = cur.parent_path();
        }
        std::reverse(chain.begin(), chain.end());

        size_t start = 0;
        for (size_t i = 0; i < chain.size(); ++i) {
            if (chain[i] == root) { start = i; break; }
        }
        for (size_t i = start; i < chain.size(); ++i)
            segments.emplace_back(chain[i].filename().string(), chain[i].string());
        segments.emplace_back(file.filename().string(), ""); // filename — not clickable
    }

    if (segments.empty()) {
        crumb_h_ = 0;
        breadcrumb_bar_->resize(panel_x, panel_y, panel_w, 0);
        update_action_button();
        return;
    }

    update_action_button();

    // ── measure & layout: one line per directory ───────────────────────────
    fl_font(FL_HELVETICA, font_size_);
    const int ROW_H   = font_size_ + 8; // button height per row
    const int ROW_GAP = 2;              // gap between rows
    const int MARGIN  = 6;              // left/right edge inset
    const int PAD     = 6;              // label padding inside widget

    // Helper: truncate label with "\u2026" on UTF-8 codepoint boundaries until it fits within max_pixels.
    auto truncate = [&](const std::string& s, int max_pixels) -> std::string {
        if (static_cast<int>(fl_width(s.c_str())) + PAD * 2 <= max_pixels)
            return s;
        const std::string ellipsis = "\u2026"; // UTF-8 HORIZONTAL ELLIPSIS
        int ew = static_cast<int>(fl_width(ellipsis.c_str()));
        std::string r = s;
        while (!r.empty() &&
               static_cast<int>(fl_width(r.c_str())) + ew + PAD * 2 > max_pixels) {
            r = pop_utf8_codepoint(r);
        }
        return r + ellipsis;
    };

    // Total bar height: rows * (ROW_H + row gap) + top/bottom margins.
    crumb_h_ = static_cast<int>(segments.size()) * (ROW_H + ROW_GAP) + ROW_GAP * 2;
    breadcrumb_bar_->resize(panel_x, panel_y, panel_w, crumb_h_);

    breadcrumb_bar_->begin();
    for (size_t i = 0; i < segments.size(); ++i) {
        const auto& [label, abs_path] = segments[i];
        bool is_dir = !abs_path.empty();

        int indent = std::min(static_cast<int>(i) * 8, std::max(0, (panel_w - 40) / 4));
        int bx = panel_x + MARGIN + indent;
        int by = panel_y + ROW_GAP + static_cast<int>(i) * (ROW_H + ROW_GAP);
        int bw = std::max(panel_w - MARGIN * 2 - indent, 20);

        const ContainerKind ck = is_dir ? classify_container_file(abs_path) : ContainerKind::NotContainer;
        std::string display_name;
        Fl_Color crumb_color = fl_rgb_color(100, 180, 255);
        if (!is_dir) {
            display_name = label;
        } else if (ck == ContainerKind::Pdf) {
            display_name = "[PDF] " + label;
            crumb_color = fl_rgb_color(155, 205, 255);
        } else if (ck == ContainerKind::Djvu) {
            display_name = "[DJVU] " + label;
            crumb_color = fl_rgb_color(240, 160, 140);
        } else if (ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) {
            display_name = "[" + container_badge_label(abs_path) + "] " + label;
            crumb_color = fl_rgb_color(115, 220, 215);
        } else if (ck == ContainerKind::Archive) {
            display_name = "[" + container_badge_label(abs_path) + "] " + label;
            crumb_color = fl_rgb_color(240, 195, 115);
        } else {
            display_name = "[DIR] " + label;
        }
        std::string dlabel = truncate(display_name, bw);

        if (is_dir) {
            auto* d = new CrumbData{abs_path, this, false};
            Fl_Button* btn = new Fl_Button(bx, by, bw, ROW_H);
            btn->copy_label(dlabel.c_str());
            btn->box(FL_FLAT_BOX);
            btn->color(fl_darker(FL_DARK2));
            btn->labelcolor(crumb_color);
            btn->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            btn->labelsize(font_size_);
            btn->labelfont(FL_HELVETICA);
            btn->tooltip(d->path.c_str());
            btn->user_data(d);
            btn->callback([](Fl_Widget*, void* ud) {
                auto* d = static_cast<CrumbData*>(ud);
                if (d->panel->on_dir_clicked) d->panel->on_dir_clicked(d->path);
            }, d);
        } else {
            auto* d = new CrumbData{current_filepath_, this, true};
            Fl_Button* btn = new Fl_Button(bx, by, bw, ROW_H);
            btn->copy_label(dlabel.c_str());
            btn->box(FL_FLAT_BOX);
            btn->color(fl_darker(FL_DARK2));
            btn->labelcolor(FL_WHITE);
            btn->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            btn->labelsize(font_size_);
            btn->labelfont(FL_HELVETICA);
            btn->tooltip(d->path.c_str());
            btn->user_data(d);
            btn->callback([](Fl_Widget*, void* ud) {
                auto* d = static_cast<CrumbData*>(ud);
                if (d->panel->on_file_clicked) d->panel->on_file_clicked(d->path);
            }, d);
        }
    }
    breadcrumb_bar_->end();

    update_action_button();
    breadcrumb_bar_->redraw();
}

// ── display_info ───────────────────────────────────────────────────────────

void InfoPanel::apply_duplicates_ui(const std::vector<std::string>& duplicates) {
    current_duplicates_ = duplicates;
    if (dup_browser_ && dup_header_) {
        dup_browser_->clear();
        if (!duplicates.empty()) {
            std::string header = "=== Duplicate Copies (" + std::to_string(duplicates.size()) + ") ===";
            dup_header_->copy_label(header.c_str());
            for (const auto& dup : duplicates) {
                dup_browser_->add(dup.c_str());
            }
        }
    }
}

std::string InfoPanel::build_full_text(const std::vector<std::string>& duplicates,
                                       const std::string& exif_text) const {
    std::string out = base_info_prefix_;
    if (duplicates.empty()) {
        out += "Duplicates: None\n\n";
    } else {
        out += "Duplicates: " + std::to_string(duplicates.size()) + " other copy/copies (listed below)\n\n";
    }
    out += exif_text;
    return out;
}

void InfoPanel::poll_exif_result() {
    std::string ready_text;
    std::string ready_path;
    std::vector<std::string> ready_dups;
    bool has_dups = false;
    bool apply = false;
    {
        std::lock_guard<std::mutex> lock(exif_mutex_);
        if (exif_has_ready_ && exif_ready_seq_ == exif_seq_) {
            ready_text = std::move(exif_ready_text_);
            ready_path = std::move(exif_ready_path_);
            ready_dups = std::move(exif_ready_duplicates_);
            has_dups = exif_ready_has_duplicates_;
            exif_has_ready_ = false;
            apply = true;
        }
    }
    if (apply && ready_path == current_filepath_) {
        last_exif_filepath_ = ready_path;
        last_exif_text_ = ready_text;
        if (has_dups && ready_dups != current_duplicates_) {
            apply_duplicates_ui(ready_dups);
            if (visible()) update_action_button();
        }
        const std::string full = build_full_text(current_duplicates_, ready_text);
        text_buffer_->text(full.c_str());
    }
}

void InfoPanel::display_info(const ImageEntry& entry, const std::vector<std::string>& duplicates) {
    current_filepath_ = entry.filepath;
    apply_duplicates_ui(duplicates);
    rebuild_breadcrumb();

    std::ostringstream ss;
    ss.imbue(std::locale::classic());

    std::string filename = std::filesystem::path(entry.filepath).filename().string();
    ss << "=== File Information ===\n";
    ss << "Path: " << entry.filepath << "\n";
    ss << "Name: " << filename << "\n";

    if (entry.metadata_known) {
        ss << "Dimensions: " << entry.original_width << " x " << entry.original_height << "\n";
        if (entry.file_size > 0) {
            ss << "Size: " << format_size(entry.file_size) << "\n";
        }
        if (entry.file_timestamp > 0) {
            ss << "Modified: " << format_time(entry.file_timestamp) << "\n";
        }
    } else {
        ss << "Metadata: Not yet loaded\n";
    }

    if (entry.similarity_score > 0.0) {
        std::ostringstream sim_ss;
        sim_ss.imbue(std::locale::classic());
        sim_ss << std::fixed << std::setprecision(1) << (entry.similarity_score * 100.0) << "%";
        ss << "Similarity: " << sim_ss.str() << "\n";
    }

    base_info_prefix_ = ss.str();

    const std::string immediate_exif = (!last_exif_filepath_.empty() && last_exif_filepath_ == entry.filepath)
        ? last_exif_text_
        : "";
    text_buffer_->text(build_full_text(current_duplicates_, immediate_exif).c_str());

    // Queue asynchronous EXIF + DB duplicate validation off the UI thread.
    {
        std::lock_guard<std::mutex> lock(exif_mutex_);
        ++exif_seq_;
        exif_req_seq_ = exif_seq_;
        exif_req_path_ = entry.filepath;
        exif_req_hash_ = entry.content_hash;
        exif_req_db_path_ = db_path_;
        exif_req_candidates_ = duplicates;
        exif_has_req_ = true;
        exif_has_ready_ = false;
    }
    exif_cv_.notify_one();
}
