/*
 * utils.cpp - Utility functions for picscan
 *
 * Copyright (c) 2025 Clifford Yapp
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

#include "utils.h"
#include "platform.h"
#include "archive_image_provider.h"
#include "djvu_image_reader.h"
#include "djvu_document.h"
#include "pdf_image_provider.h"
#include "work_budget.h"
#include <thread>
#include <mutex>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <png.h>
#include <jpeglib.h>
#include <setjmp.h>
#include <xxhash.h>
#include "TinyEXIF.h"
#include <climits>

/* Utils is where we put the implementation
 * sections for stb */

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize2.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// Timer implementation
void Timer::start(const std::string& phase) {
    active_timers_[phase] = std::chrono::high_resolution_clock::now();
}

void Timer::stop(const std::string& phase) {
    auto it = active_timers_.find(phase);
    if (it != active_timers_.end()) {
	auto end_time = std::chrono::high_resolution_clock::now();
	auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - it->second);
	phase_times_[phase] += duration;
	active_timers_.erase(it);
    }
}

void Timer::print_summary() const {
    if (phase_times_.empty()) {
	std::cout << "No timing data recorded." << std::endl;
	return;
    }

    std::cout << "\n=== Timing Summary ===" << std::endl;
    std::cout << std::left << std::setw(25) << "Phase" << "Time (seconds)" << std::endl;
    std::cout << std::string(40, '-') << std::endl;

    auto total_time = std::chrono::milliseconds(0);
    for (const auto& entry : phase_times_) {
	total_time += entry.second;
    }

    for (const auto& entry : phase_times_) {
	double seconds = entry.second.count() / 1000.0;
	double percentage = (total_time.count() > 0) ? (entry.second.count() * 100.0 / total_time.count()) : 0.0;
	std::cout << std::left << std::setw(25) << entry.first
	    << std::fixed << std::setprecision(3) << seconds
	    << " (" << std::setprecision(1) << percentage << "%)" << std::endl;
    }

    std::cout << std::string(40, '-') << std::endl;
    std::cout << std::left << std::setw(25) << "TOTAL"
	<< std::fixed << std::setprecision(3) << (total_time.count() / 1000.0) << std::endl;
}

// StatusReporter implementation
StatusReporter::StatusReporter(int interval_seconds)
    : interval_seconds_(interval_seconds), current_status_("Initializing..."),
    total_count_(0), current_count_(0), running_(false) {
    }

StatusReporter::~StatusReporter() {
    stop();
}

void StatusReporter::update_status(const std::string& message) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    current_status_ = message;
}

void StatusReporter::set_total_count(int total) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    total_count_ = total;
}

void StatusReporter::set_current_count(int current) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    current_count_ = current;
}

void StatusReporter::start() {
    std::lock_guard<std::mutex> lock(status_mutex_);
    if (running_) return;

    running_ = true;
    reporter_thread_ = std::thread(&StatusReporter::report_thread, this);
}

void StatusReporter::stop() {
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (!running_) return;
        running_ = false;
    }
    stop_cv_.notify_all();
    if (reporter_thread_.joinable()) {
        reporter_thread_.join();
    }
}

void StatusReporter::report_thread() {
    std::unique_lock<std::mutex> lock(status_mutex_);
    while (running_) {
        if (stop_cv_.wait_for(lock, std::chrono::seconds(interval_seconds_), [this] { return !running_; })) {
            break;
        }
        if (!running_) break;

        std::cout << "[STATUS] " << current_status_;
        if (total_count_ > 0) {
            std::cout << " (" << current_count_ << "/" << total_count_ << " - "
                << std::fixed << std::setprecision(1)
                << (current_count_ * 100.0 / total_count_) << "%)";
        }
        std::cout << std::endl;
    }
}

struct my_jpeg_enc_error_mgr {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

static void my_jpeg_enc_error_exit(j_common_ptr cinfo) {
    auto* myerr = reinterpret_cast<my_jpeg_enc_error_mgr*>(cinfo->err);
    longjmp(myerr->setjmp_buffer, 1);
}

// Utility functions
std::vector<uint8_t> encode_jpeg(const unsigned char* rgb_data, int width, int height, int quality) {
    if (!rgb_data || width <= 0 || height <= 0) return {};

    struct jpeg_compress_struct cinfo;
    struct my_jpeg_enc_error_mgr jerr;
    unsigned char* outbuffer = nullptr;
    unsigned long outsize = 0;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = my_jpeg_enc_error_exit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_compress(&cinfo);
        if (outbuffer) free(outbuffer);
        return {};
    }

    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &outbuffer, &outsize);

    cinfo.image_width = width;
    cinfo.image_height = height;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, std::clamp(quality, 1, 100), TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    const size_t row_stride = static_cast<size_t>(width) * 3;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row_pointer[1] = { const_cast<JSAMPROW>(&rgb_data[static_cast<size_t>(cinfo.next_scanline) * row_stride]) };
        jpeg_write_scanlines(&cinfo, row_pointer, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    std::vector<uint8_t> jpeg_data;
    if (outbuffer && outsize > 0) {
        jpeg_data.assign(outbuffer, outbuffer + outsize);
    }
    if (outbuffer) free(outbuffer);
    return jpeg_data;
}

bool decode_jpeg_memory(const uint8_t* jpeg_data, size_t jpeg_size, std::vector<uint8_t>& rgb_data,
                        int& width, int& height, bool fast) {
    if (!jpeg_data || jpeg_size == 0) return false;

    struct jpeg_decompress_struct cinfo;
    struct my_jpeg_enc_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = my_jpeg_enc_error_exit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, jpeg_data, jpeg_size);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    cinfo.out_color_space = JCS_RGB;
    if (fast) {
        cinfo.dct_method = JDCT_IFAST;
        cinfo.do_fancy_upsampling = FALSE;
    }

    jpeg_start_decompress(&cinfo);

    width = static_cast<int>(cinfo.output_width);
    height = static_cast<int>(cinfo.output_height);
    int channels = cinfo.output_components;

    if (channels != 3 || width <= 0 || height <= 0) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    rgb_data.resize(static_cast<size_t>(width) * height * channels);
    int row_stride = width * channels;

    while (cinfo.output_scanline < cinfo.output_height) {
        unsigned char* row = rgb_data.data() + static_cast<size_t>(cinfo.output_scanline) * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return true;
}

namespace {

std::string lower_ascii_sv(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

bool ends_with_ci(std::string_view s, const char* suffix) {
    const size_t sl = std::strlen(suffix);
    if (s.size() < sl) return false;
    const size_t off = s.size() - sl;
    for (size_t i = 0; i < sl; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool is_raster_image_ext_lower(std::string_view ext) {
    return ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "bmp" ||
           ext == "tga" || ext == "webp" || ext == "tif" || ext == "tiff" ||
           ext == "gif" || ext == "ppm" || ext == "pgm" || ext == "pnm" ||
           ext == "psd" || ext == "hdr" || ext == "djvu" || ext == "djv"
#ifdef PICEXPLORE_HAVE_OPENJPEG
           || ext == "jp2" || ext == "j2k" || ext == "j2c" || ext == "jpx"
#endif
#ifdef PICEXPLORE_HAVE_AVIF
           || ext == "avif"
#endif
#ifdef PICEXPLORE_HAVE_JXL
           || ext == "jxl"
#endif
#ifdef PICEXPLORE_HAVE_HEIF
           || ext == "heic" || ext == "heif" || ext == "hif"
#ifndef PICEXPLORE_HAVE_AVIF
           || ext == "avif"
#endif
#endif
           ;
}

} // namespace

ContainerKind classify_container_file(const std::string& filepath) {
    std::string_view p(filepath);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    size_t slash = p.find_last_of("/\\");
    std::string_view name = (slash == std::string_view::npos) ? p : p.substr(slash + 1);
    if (name.size() < 4) return ContainerKind::None;

    if (ends_with_ci(name, ".pdf")) return ContainerKind::Pdf;
    if (ends_with_ci(name, ".djvu") || ends_with_ci(name, ".djv")) return ContainerKind::Djvu;

    // Office & Ebook ZIP containers (including OpenOffice 1.x XML-in-ZIP .sxw/.sxi/.sxc/.sxd)
    if (ends_with_ci(name, ".odt") || ends_with_ci(name, ".odp") ||
        ends_with_ci(name, ".ods") || ends_with_ci(name, ".odg") ||
        ends_with_ci(name, ".docx") || ends_with_ci(name, ".pptx") ||
        ends_with_ci(name, ".xlsx") || ends_with_ci(name, ".epub") ||
        ends_with_ci(name, ".sxw") || ends_with_ci(name, ".sxi") ||
        ends_with_ci(name, ".sxc") || ends_with_ci(name, ".sxd")) {
        return ContainerKind::OfficeZip;
    }

#ifdef PICEXPLORE_HAVE_LIBREOFFICEKIT
    // Legacy & non-ZIP Office/LibreOffice documents handled via isolated picexplore-lok-helper
    if (ends_with_ci(name, ".doc") || ends_with_ci(name, ".dot") ||
        ends_with_ci(name, ".ppt") || ends_with_ci(name, ".pps") ||
        ends_with_ci(name, ".xls") || ends_with_ci(name, ".xlt") ||
        ends_with_ci(name, ".rtf") || ends_with_ci(name, ".wpd") ||
        ends_with_ci(name, ".pub") || ends_with_ci(name, ".vsd") ||
        ends_with_ci(name, ".vsdx") || ends_with_ci(name, ".pages") ||
        ends_with_ci(name, ".key") || ends_with_ci(name, ".numbers") ||
        ends_with_ci(name, ".cdr") || ends_with_ci(name, ".abw")) {
        return ContainerKind::LegacyDoc;
    }
#endif

    // Random-access ZIP archives
    if (ends_with_ci(name, ".zip") || ends_with_ci(name, ".cbz")) {
        return ContainerKind::Archive;
    }

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
    // Sequential / libarchive archives
    if (ends_with_ci(name, ".tar.gz") || ends_with_ci(name, ".tgz") ||
        ends_with_ci(name, ".tar.bz2") || ends_with_ci(name, ".tbz2") ||
        ends_with_ci(name, ".tar.xz") || ends_with_ci(name, ".txz") ||
        ends_with_ci(name, ".tar.zst") || ends_with_ci(name, ".tzst") ||
        ends_with_ci(name, ".tar") || ends_with_ci(name, ".7z") ||
        ends_with_ci(name, ".cbt")) {
        return ContainerKind::Archive;
    }
#endif

    return ContainerKind::None;
}

bool is_pdf_file(const std::string& filepath) {
    return classify_container_file(filepath) == ContainerKind::Pdf;
}

bool is_djvu_file(const std::string& filepath) {
    return classify_container_file(filepath) == ContainerKind::Djvu;
}

bool is_office_container_file(const std::string& filepath) {
    const ContainerKind ck = classify_container_file(filepath);
    return ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc;
}

bool is_archive_file(const std::string& filepath) {
    return classify_container_file(filepath) == ContainerKind::Archive;
}

bool is_container_file(const std::string& filepath) {
    return classify_container_file(filepath) != ContainerKind::None;
}

bool is_sequential_archive_file(const std::string& filepath) {
    if (classify_container_file(filepath) != ContainerKind::Archive) return false;
    std::string_view p(filepath);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    return !(ends_with_ci(p, ".zip") || ends_with_ci(p, ".cbz"));
}

std::string container_badge_label(const std::string& filepath) {
    std::string_view p(filepath);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    size_t slash = p.find_last_of("/\\");
    std::string_view name = (slash == std::string_view::npos) ? p : p.substr(slash + 1);
    if (ends_with_ci(name, ".tar.gz"))  return "TAR.GZ";
    if (ends_with_ci(name, ".tar.bz2")) return "TAR.BZ2";
    if (ends_with_ci(name, ".tar.xz"))  return "TAR.XZ";
    if (ends_with_ci(name, ".tar.zst")) return "TAR.ZST";
    size_t dot = name.find_last_of('.');
    if (dot != std::string_view::npos && dot + 1 < name.size()) {
        std::string badge;
        for (char c : name.substr(dot + 1)) {
            badge.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
        return badge;
    }
    return "DIR";
}

std::string make_virtual_pdf_path(const std::string& pdf_path, int page, int obj_num, const std::string& ext) {
    std::string base = pdf_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    std::string clean_ext;
    for (char c : ext) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            clean_ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    if (clean_ext.empty()) clean_ext = "png";
    char leaf[96];
    if (is_pdf_mosaic_id(obj_num)) {
        const int mp = pdf_mosaic_page(obj_num);
        const int mg = pdf_mosaic_group(obj_num) + 1;
        snprintf(leaf, sizeof(leaf), "/p%04d_mosaic%02d.%s",
                 std::max(1, page > 0 ? page : mp), mg, clean_ext.c_str());
    } else {
        snprintf(leaf, sizeof(leaf), "/p%04d_obj%04d.%s",
                 std::max(0, page), std::max(0, obj_num), clean_ext.c_str());
    }
    return base + leaf;
}

std::string make_virtual_djvu_path(const std::string& djvu_path, int page) {
    std::string base = djvu_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    char leaf[32];
    snprintf(leaf, sizeof(leaf), "/p%04d.djvu", std::max(1, page));
    return base + leaf;
}

std::string make_virtual_archive_path(const std::string& container_path, const std::string& member_path) {
    std::string base = container_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    std::string rel = member_path;
    std::replace(rel.begin(), rel.end(), '\\', '/');
    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    return base + "/" + rel;
}

VirtualImagePath parse_virtual_image_path(const std::string& filepath) {
    VirtualImagePath out;
    std::string_view sv(filepath);
    if (sv.size() < 6) return out;

    // 1. Fast check for PDF virtual path (<pdf_path>/pNNNN_objMMMM.ext)
    size_t last_slash = sv.find_last_of("/\\");
    if (last_slash != std::string_view::npos && last_slash >= 4 && last_slash + 1 < sv.size()) {
        std::string_view parent = sv.substr(0, last_slash);
        if (ends_with_ci(parent, ".pdf")) {
            std::string_view leaf = sv.substr(last_slash + 1);
            if (leaf.size() >= 9 && leaf[0] == 'p') {
                size_t pos = 1;
                int page = 0;
                size_t page_digits = 0;
                while (pos < leaf.size() && std::isdigit(static_cast<unsigned char>(leaf[pos]))) {
                    if (page_digits > 8) break;
                    page = page * 10 + (leaf[pos] - '0');
                    ++pos;
                    ++page_digits;
                }
                const bool is_obj = (page_digits > 0 && page_digits <= 8 && pos + 4 < leaf.size() &&
                                     leaf.compare(pos, 4, "_obj") == 0);
                const bool is_mosaic = (!is_obj && page_digits > 0 && page_digits <= 8 && pos + 7 < leaf.size() &&
                                        leaf.compare(pos, 7, "_mosaic") == 0);
                if (is_obj || is_mosaic) {
                    pos += is_obj ? 4 : 7;
                    int id_val = 0;
                    size_t id_digits = 0;
                    while (pos < leaf.size() && std::isdigit(static_cast<unsigned char>(leaf[pos]))) {
                        if (id_digits > 9) break;
                        id_val = id_val * 10 + (leaf[pos] - '0');
                        ++pos;
                        ++id_digits;
                    }
                    const bool valid_id = is_obj
                        ? (id_digits > 0 && id_digits <= 9 && id_val > 0)
                        : (id_digits > 0 && id_digits <= 4 && id_val >= 1 && id_val <= 64 && page > 0);
                    if (valid_id && pos < leaf.size() && leaf[pos] == '.') {
                        std::string_view ext = leaf.substr(pos + 1);
                        if (!ext.empty() && ext.size() <= 8) {
                            bool alnum = true;
                            std::string lower_ext;
                            lower_ext.reserve(ext.size());
                            for (char c : ext) {
                                if (!std::isalnum(static_cast<unsigned char>(c))) { alnum = false; break; }
                                lower_ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                            }
                            if (alnum) {
                                out.is_virtual = true;
                                out.kind = ContainerKind::Pdf;
                                out.container_path.assign(parent.data(), parent.size());
                                out.page = page;
                                out.obj_num = is_obj ? id_val : make_pdf_mosaic_id(page, id_val - 1);
                                out.ext = std::move(lower_ext);
                                return out;
                            }
                        }
                    }
                }
            }
        } else if (ends_with_ci(parent, ".djvu") || ends_with_ci(parent, ".djv")) {
            std::string_view leaf = sv.substr(last_slash + 1);
            if (leaf.size() >= 7 && leaf[0] == 'p' && ends_with_ci(leaf, ".djvu")) {
                const size_t dot_pos = leaf.size() - 5;
                int page = 0;
                size_t digits = 0;
                bool all_digits = true;
                for (size_t i = 1; i < dot_pos; ++i) {
                    if (!std::isdigit(static_cast<unsigned char>(leaf[i])) || digits > 7) {
                        all_digits = false;
                        break;
                    }
                    page = page * 10 + (leaf[i] - '0');
                    ++digits;
                }
                if (all_digits && digits > 0 && page > 0) {
                    out.is_virtual = true;
                    out.kind = ContainerKind::Djvu;
                    out.container_path.assign(parent.data(), parent.size());
                    out.page = page;
                    out.ext = "djvu";
                    return out;
                }
            }
        }
    }

    // 2. Check for Office/Archive container prefix (<container_path>/<relative/member/img.ext>)
    // Only consider paths whose leaf has a supported raster image extension.
    if (last_slash == std::string_view::npos || last_slash + 1 >= sv.size()) return out;
    std::string_view leaf = sv.substr(last_slash + 1);
    size_t dot = leaf.find_last_of('.');
    if (dot == std::string_view::npos || dot + 1 >= leaf.size()) return out;
    std::string lower_ext = lower_ascii_sv(leaf.substr(dot + 1));
    if (!is_raster_image_ext_lower(lower_ext)) return out;

    size_t search = 0;
    while (search < sv.size()) {
        size_t sep = sv.find_first_of("/\\", search);
        if (sep == std::string_view::npos || sep + 1 >= sv.size()) break;
        if (sep >= 4) {
            std::string prefix(sv.data(), sep);
            const ContainerKind kind = classify_container_file(prefix);
            if (kind == ContainerKind::OfficeZip || kind == ContainerKind::LegacyDoc ||
                kind == ContainerKind::Archive) {
                std::string_view member = sv.substr(sep + 1);
                if (!member.empty() && member.find("..") == std::string_view::npos) {
                    out.is_virtual = true;
                    out.kind = kind;
                    out.container_path = std::move(prefix);
                    out.member_path.assign(member.data(), member.size());
                    std::replace(out.member_path.begin(), out.member_path.end(), '\\', '/');
                    out.ext = std::move(lower_ext);
                    return out;
                }
            }
        }
        search = sep + 1;
    }

    return out;
}

bool is_image_file(const std::string& filepath) {
    if (parse_virtual_image_path(filepath).is_virtual) return true;
    std::string_view p(filepath);
    size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos) return false;
    size_t slash = p.find_last_of("/\\");
    if (slash != std::string_view::npos && dot < slash) return false;
    std::string_view ext_view = p.substr(dot);
    if (ext_view.size() > 8) return false;
    char buf[9];
    for (size_t i = 0; i < ext_view.size(); ++i) {
        buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(ext_view[i])));
    }
    std::string_view ext(buf, ext_view.size());
    return (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp" ||
            ext == ".tga" || ext == ".webp" || ext == ".tif" || ext == ".tiff" ||
            ext == ".gif" || ext == ".ppm" || ext == ".pgm" || ext == ".pnm" ||
            ext == ".psd" || ext == ".hdr"
#ifdef PICEXPLORE_HAVE_OPENJPEG
            || ext == ".jp2" || ext == ".j2k" || ext == ".j2c" || ext == ".jpx"
#endif
#ifdef PICEXPLORE_HAVE_AVIF
            || ext == ".avif"
#endif
#ifdef PICEXPLORE_HAVE_JXL
            || ext == ".jxl"
#endif
#ifdef PICEXPLORE_HAVE_HEIF
            || ext == ".heic" || ext == ".heif" || ext == ".hif"
#ifndef PICEXPLORE_HAVE_AVIF
            || ext == ".avif"
#endif
#endif
            );
}

bool normalized_path_is_within(std::string_view path, std::string_view directory) {
    while (directory.size() > 1 && (directory.back() == '/' || directory.back() == '\\')) {
        directory.remove_suffix(1);
    }
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
        path.remove_suffix(1);
    }
    if (directory.empty()) return false;
    if (directory == "/") return !path.empty() && path.front() == '/';
    if (path.size() < directory.size()) return false;
    if (path.compare(0, directory.size(), directory) != 0) return false;
    return path.size() == directory.size() || path[directory.size()] == '/' || path[directory.size()] == '\\';
}

static bool fast_path_is_within(std::string_view path, std::string_view root) {
    if (root.empty()) return false;
    // Fast zero-allocation path when both are already clean absolute paths without /./ or /../
    if (!path.empty() && path.front() == '/' && root.front() == '/' &&
        path.find("/.") == std::string_view::npos && root.find("/.") == std::string_view::npos) {
        return normalized_path_is_within(path, root);
    }
    return path_is_within(std::string(path), std::string(root));
}

std::string get_picexplore_cache_dir(bool create_if_missing) {
    struct CachedEnvDir {
        std::string last_override, last_xdg, last_home;
        std::string resolved;
        bool initialized = false;
    };
    thread_local CachedEnvDir env_cache;
    const char* override_dir = getenv("PICEXPLORE_CACHE_DIR");
    const char* xdg = getenv("XDG_CACHE_HOME");
#if defined(_WIN32)
    const char* home = getenv("LOCALAPPDATA");
    if (!home || !home[0]) home = getenv("USERPROFILE");
#else
    const char* home = getenv("HOME");
#endif
    std::string_view ov = override_dir ? std::string_view(override_dir) : std::string_view();
    std::string_view xv = xdg ? std::string_view(xdg) : std::string_view();
    std::string_view hv = home ? std::string_view(home) : std::string_view();

    if (!env_cache.initialized || env_cache.last_override != ov || env_cache.last_xdg != xv || env_cache.last_home != hv) {
        env_cache.last_override.assign(ov);
        env_cache.last_xdg.assign(xv);
        env_cache.last_home.assign(hv);
        if (!ov.empty()) {
            env_cache.resolved = normalize_path(env_cache.last_override);
        } else if (!xv.empty()) {
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_xdg) / "picexplore").string());
        } else if (!hv.empty()) {
#if defined(_WIN32)
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_home) / "picexplore").string());
#elif defined(__APPLE__)
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_home) / "Library/Caches/picexplore").string());
#else
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_home) / ".cache/picexplore").string());
#endif
        } else {
            env_cache.resolved = (std::filesystem::temp_directory_path() / "picexplore").string();
        }
        env_cache.initialized = true;
    }

    if (create_if_missing && !env_cache.resolved.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(env_cache.resolved, ec);
    }
    return env_cache.resolved;
}

bool is_ignored_directory_name(std::string_view dir_name) {
    return dir_name == ".git" || dir_name == ".hg" || dir_name == ".svn" ||
           dir_name == ".bzr" || dir_name == ".cache" || dir_name == ".thumbnails" ||
           dir_name == ".Trash" || dir_name == ".Trash-1000" ||
           dir_name == "node_modules" || dir_name == "__pycache__";
}

bool is_cache_or_db_path(const std::string& path, const std::string& db_path) {
    if (path.empty()) return false;

    std::string_view p = path;
    // Fast filename check first (zero allocations)
    size_t last_slash = p.find_last_of("/\\");
    std::string_view filename = (last_slash == std::string_view::npos) ? p : p.substr(last_slash + 1);

    if (filename == "images.db" || filename == "images.db-lock" ||
        filename == "cache.db" || filename == "cache.db-lock" ||
        filename == "thumbnails.db" || filename == "thumbnails.db-lock" ||
        filename == "data.mdb" || filename == "lock.mdb" ||
        filename == ".picexplore") {
        return true;
    }

    if (fast_path_is_within(p, "/tmp/picexplore")) return true;
    if (fast_path_is_within(p, get_picexplore_cache_dir(false))) return true;

    if (!db_path.empty()) {
        std::string_view dbv(db_path);
        if (!p.empty() && p.front() == '/' && dbv.front() == '/' &&
            p.find("/.") == std::string_view::npos && dbv.find("/.") == std::string_view::npos) {
            if (p == dbv) return true;
            if (p.size() == dbv.size() + 5 && p.compare(0, dbv.size(), dbv) == 0 &&
                p.compare(dbv.size(), 5, "-lock") == 0) return true;
        } else {
            std::string np = normalize_path(path);
            std::string ndb = normalize_path(db_path);
            if (np == ndb || np == ndb + "-lock") return true;
        }
    }

    return false;
}

#include <webp/decode.h>
#ifdef PICEXPLORE_HAVE_WEBPDEMUX
#include <webp/demux.h>
#endif
#include <tiffio.h>
#ifdef PICEXPLORE_HAVE_OPENJPEG
#include <openjpeg.h>
#endif
#ifdef PICEXPLORE_HAVE_AVIF
#include <avif/avif.h>
#endif
#ifdef PICEXPLORE_HAVE_JXL
#include <jxl/decode.h>
#endif
#ifdef PICEXPLORE_HAVE_HEIF
#include <libheif/heif.h>
#endif
#include <fstream>

bool get_image_info(const std::string& filepath, int* width, int* height) {
    if (!width || !height) return false;
    const auto result = probe_image(filepath);
    *width = result.width; *height = result.height;
    return bool(result);
}

static bool decode_webp_buffer_scaled(const uint8_t* data, size_t size, int target_w, int target_h,
                                      std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                                      int* orig_w = nullptr, int* orig_h = nullptr) {
    if (!data || size < 12) return false;

    WebPDecoderConfig config;
    if (!WebPInitDecoderConfig(&config)) return false;
    if (WebPGetFeatures(data, size, &config.input) != VP8_STATUS_OK) return false;

    const int orig_w_val = config.input.width;
    const int orig_h_val = config.input.height;
    if (orig_w) *orig_w = orig_w_val;
    if (orig_h) *orig_h = orig_h_val;
    if (orig_w_val <= 0 || orig_h_val <= 0) return false;

    // Animated WebPs require libwebpdemux to extract frame 1 (WebPDecode rejects them directly).
    if (config.input.has_animation) {
#ifdef PICEXPLORE_HAVE_WEBPDEMUX
        WebPData wp_data{data, size};
        WebPDemuxer* demux = WebPDemux(&wp_data);
        if (!demux) return false;
        WebPIterator iter{};
        bool ok = false;
        if (WebPDemuxGetFrame(demux, 1, &iter)) {
            int tw = orig_w_val, th = orig_h_val;
            if (target_w > 0 && target_h > 0 && (orig_w_val > target_w || orig_h_val > target_h)) {
                const double sc = std::min(double(target_w) / orig_w_val, double(target_h) / orig_h_val);
                tw = std::max(1, static_cast<int>(std::llround(orig_w_val * sc)));
                th = std::max(1, static_cast<int>(std::llround(orig_h_val * sc)));
            }
            if (uint64_t(tw) * th <= 64000000ULL) {
                WebPDecoderConfig fcfg;
                if (WebPInitDecoderConfig(&fcfg)) {
                    fcfg.options.use_scaling = (tw != iter.width || th != iter.height) ? 1 : 0;
                    fcfg.options.scaled_width = tw;
                    fcfg.options.scaled_height = th;
                    fcfg.output.colorspace = MODE_RGB;
                    rgb_out.resize(static_cast<size_t>(tw) * th * 3);
                    fcfg.output.u.RGBA.rgba = rgb_out.data();
                    fcfg.output.u.RGBA.stride = tw * 3;
                    fcfg.output.u.RGBA.size = rgb_out.size();
                    fcfg.output.is_external_memory = 1;
                    ok = (WebPDecode(iter.fragment.bytes, iter.fragment.size, &fcfg) == VP8_STATUS_OK);
                    WebPFreeDecBuffer(&fcfg.output);
                    if (ok) { out_w = tw; out_h = th; }
                    else rgb_out.clear();
                }
            }
            WebPDemuxReleaseIterator(&iter);
        }
        WebPDemuxDelete(demux);
        return ok;
#else
        return false;
#endif
    }

    int tw = target_w;
    int th = target_h;
    if (tw <= 0 || th <= 0) {
        tw = orig_w_val;
        th = orig_h_val;
    } else {
        double scale = std::min({1.0, static_cast<double>(tw) / orig_w_val, static_cast<double>(th) / orig_h_val});
        tw = std::max(1, static_cast<int>(std::llround(orig_w_val * scale)));
        th = std::max(1, static_cast<int>(std::llround(orig_h_val * scale)));
    }
    if (static_cast<uint64_t>(tw) * th > 64000000ULL) return false;

    config.options.use_scaling = (tw != orig_w_val || th != orig_h_val) ? 1 : 0;
    config.options.scaled_width = tw;
    config.options.scaled_height = th;
    config.output.colorspace = MODE_RGB;

    rgb_out.resize(static_cast<size_t>(tw) * th * 3);
    config.output.u.RGBA.rgba = rgb_out.data();
    config.output.u.RGBA.stride = tw * 3;
    config.output.u.RGBA.size = rgb_out.size();
    config.output.is_external_memory = 1;

    const bool ok = (WebPDecode(data, size, &config) == VP8_STATUS_OK);
    WebPFreeDecBuffer(&config.output);
    if (!ok) { rgb_out.clear(); return false; }
    out_w = tw;
    out_h = th;
    return true;
}

bool load_webp_file(const std::string& filepath, int target_w, int target_h, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h, int* orig_w, int* orig_h) {
    std::ifstream file(filepath, std::ios::binary | std::ios::ate);
    if (!file) return false;
    size_t fsize = file.tellg();
    file.seekg(0, std::ios::beg);
    if (fsize == 0 || fsize > 128ULL * 1024 * 1024) return false;

    std::vector<uint8_t> data(fsize);
    if (!file.read(reinterpret_cast<char*>(data.data()), fsize)) return false;

    return decode_webp_buffer_scaled(data.data(), data.size(), target_w, target_h, rgb_out, out_w, out_h, orig_w, orig_h);
}

// Bounded-memory streaming downscale for arbitrarily large TIFFs (tiled, strip-based,
// or 8-bit contiguous scanline) so >16MP/100MB scans generate thumbnails cleanly without
// allocating a full-resolution W*H*4 RGBA buffer.
static bool load_tiff_scaled_streaming(TIFF* tif, uint32_t w, uint32_t h,
                                       int target_w, int target_h,
                                       std::vector<uint8_t>& rgb_out,
                                       int& out_w, int& out_h,
                                       const std::atomic<bool>* cancelled) {
    if (!tif || w == 0 || h == 0 || target_w <= 0 || target_h <= 0) return false;
    if (w <= static_cast<uint32_t>(target_w) && h <= static_cast<uint32_t>(target_h)) return false;

    uint16_t orientation = ORIENTATION_TOPLEFT;
    TIFFGetFieldDefaulted(tif, TIFFTAG_ORIENTATION, &orientation);
    if (orientation != ORIENTATION_TOPLEFT) return false;

    const double scale = std::min(static_cast<double>(target_w) / w, static_cast<double>(target_h) / h);
    const int dw = std::max(1, static_cast<int>(std::llround(w * scale)));
    const int dh = std::max(1, static_cast<int>(std::llround(h * scale)));
    if (static_cast<uint64_t>(dw) * dh > 16000000ULL) return false;

    std::vector<uint32_t> acc(static_cast<size_t>(dw) * dh * 4, 0);
    auto accum_rgba_row = [&](uint32_t src_y, uint32_t src_x0, uint32_t count, const uint32_t* rgba) {
        const int ty = std::min(dh - 1, static_cast<int>((static_cast<uint64_t>(src_y) * dh) / h));
        uint32_t* dst_row = acc.data() + static_cast<size_t>(ty) * dw * 4;
        for (uint32_t i = 0; i < count; ++i) {
            const int tx = std::min(dw - 1, static_cast<int>((static_cast<uint64_t>(src_x0 + i) * dw) / w));
            const uint32_t px = rgba[i];
            uint32_t* s = dst_row + static_cast<size_t>(tx) * 4;
            s[0] += TIFFGetR(px);
            s[1] += TIFFGetG(px);
            s[2] += TIFFGetB(px);
            s[3] += 1;
        }
    };

    bool streamed = false;
    if (TIFFIsTiled(tif)) {
        uint32_t tw = 0, th = 0;
        TIFFGetField(tif, TIFFTAG_TILEWIDTH, &tw);
        TIFFGetField(tif, TIFFTAG_TILELENGTH, &th);
        if (tw > 0 && th > 0 && static_cast<uint64_t>(tw) * th <= 8000000ULL) {
            std::vector<uint32_t> tile(static_cast<size_t>(tw) * th);
            bool ok = true;
            for (uint32_t y0 = 0; y0 < h && ok; y0 += th) {
                const uint32_t rows = std::min(th, h - y0);
                for (uint32_t x0 = 0; x0 < w; x0 += tw) {
                    if (cancelled && cancelled->load(std::memory_order_relaxed)) { ok = false; break; }
                    if (!TIFFReadRGBATile(tif, x0, y0, tile.data())) { ok = false; break; }
                    const uint32_t cols = std::min(tw, w - x0);
                    for (uint32_t r = 0; r < rows; ++r) {
                        const uint32_t* src_row = tile.data() + static_cast<size_t>(th - 1 - r) * tw;
                        accum_rgba_row(y0 + r, x0, cols, src_row);
                    }
                }
            }
            streamed = ok;
        }
    } else {
        uint32_t rps = h;
        TIFFGetFieldDefaulted(tif, TIFFTAG_ROWSPERSTRIP, &rps);
        if (rps == 0 || rps > h) rps = h;
        if (static_cast<uint64_t>(w) * rps <= 8000000ULL) {
            std::vector<uint32_t> strip(static_cast<size_t>(w) * rps);
            bool ok = true;
            for (uint32_t y0 = 0; y0 < h; y0 += rps) {
                if (cancelled && cancelled->load(std::memory_order_relaxed)) { ok = false; break; }
                const uint32_t rows = std::min(rps, h - y0);
                if (!TIFFReadRGBAStrip(tif, y0, strip.data())) { ok = false; break; }
                for (uint32_t r = 0; r < rows; ++r) {
                    const uint32_t* src_row = strip.data() + static_cast<size_t>(rows - 1 - r) * w;
                    accum_rgba_row(y0 + r, 0, w, src_row);
                }
            }
            streamed = ok;
        } else {
            uint16_t bps = 8, spp = 1, planar = PLANARCONFIG_CONTIG, photo = PHOTOMETRIC_RGB;
            TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bps);
            TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
            TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar);
            TIFFGetFieldDefaulted(tif, TIFFTAG_PHOTOMETRIC, &photo);
            const tmsize_t sl_sz = TIFFScanlineSize(tif);
            if (sl_sz > 0 && bps == 8 && planar == PLANARCONFIG_CONTIG &&
                ((spp >= 3 && photo == PHOTOMETRIC_RGB) ||
                 (spp >= 1 && (photo == PHOTOMETRIC_MINISBLACK || photo == PHOTOMETRIC_MINISWHITE)))) {
                std::vector<uint8_t> row_buf(static_cast<size_t>(sl_sz));
                bool ok = true;
                for (uint32_t y = 0; y < h; ++y) {
                    if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) { ok = false; break; }
                    if (TIFFReadScanline(tif, row_buf.data(), y) < 0) { ok = false; break; }
                    const int ty = std::min(dh - 1, static_cast<int>((static_cast<uint64_t>(y) * dh) / h));
                    uint32_t* dst_row = acc.data() + static_cast<size_t>(ty) * dw * 4;
                    for (uint32_t x = 0; x < w; ++x) {
                        const int tx = std::min(dw - 1, static_cast<int>((static_cast<uint64_t>(x) * dw) / w));
                        uint32_t* s = dst_row + static_cast<size_t>(tx) * 4;
                        if (photo == PHOTOMETRIC_RGB) {
                            s[0] += row_buf[static_cast<size_t>(x) * spp + 0];
                            s[1] += row_buf[static_cast<size_t>(x) * spp + 1];
                            s[2] += row_buf[static_cast<size_t>(x) * spp + 2];
                        } else {
                            uint8_t v = row_buf[static_cast<size_t>(x) * spp];
                            if (photo == PHOTOMETRIC_MINISWHITE) v = static_cast<uint8_t>(255 - v);
                            s[0] += v; s[1] += v; s[2] += v;
                        }
                        s[3] += 1;
                    }
                }
                streamed = ok;
            }
        }
    }

    if (!streamed) return false;
    rgb_out.resize(static_cast<size_t>(dw) * dh * 3);
    for (size_t i = 0; i < static_cast<size_t>(dw) * dh; ++i) {
        const uint32_t c = acc[i * 4 + 3];
        if (c > 0) {
            rgb_out[i * 3 + 0] = static_cast<uint8_t>((acc[i * 4 + 0] + c / 2) / c);
            rgb_out[i * 3 + 1] = static_cast<uint8_t>((acc[i * 4 + 1] + c / 2) / c);
            rgb_out[i * 3 + 2] = static_cast<uint8_t>((acc[i * 4 + 2] + c / 2) / c);
        } else {
            rgb_out[i * 3 + 0] = rgb_out[i * 3 + 1] = rgb_out[i * 3 + 2] = 0;
        }
    }
    out_w = dw;
    out_h = dh;
    return true;
}

bool load_tiff_file(const std::string& filepath, int target_w, int target_h, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h, int* orig_w, int* orig_h, const std::atomic<bool>* cancelled) {
    static std::once_flag tiff_silent_once;
    std::call_once(tiff_silent_once, [] {
        TIFFSetWarningHandler(nullptr);
        TIFFSetErrorHandler(nullptr);
    });
    TIFF* tif = TIFFOpen(filepath.c_str(), "r");
    if (!tif) return false;

    uint32_t w = 0, h = 0;
    TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w);
    TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h);

    if (orig_w) *orig_w = static_cast<int>(w);
    if (orig_h) *orig_h = static_cast<int>(h);

    if (w == 0 || h == 0) {
        TIFFClose(tif);
        return false;
    }

    if (target_w > 0 && target_h > 0 && (w > static_cast<uint32_t>(target_w) || h > static_cast<uint32_t>(target_h))) {
        if (load_tiff_scaled_streaming(tif, w, h, target_w, target_h, rgb_out, out_w, out_h, cancelled)) {
            TIFFClose(tif);
            return true;
        }
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            TIFFClose(tif);
            return false;
        }
    }

    // The whole-image RGBA and floating-point TIFF fallbacks require full-image work buffers.
    if (uint64_t(w) * h > 16000000) {
        TIFFClose(tif);
        return false;
    }

    std::vector<uint8_t> full_rgb;
    bool read_success = false;

    // Fast path: high-level RGBA converter (handles 8/16-bit int, palette, CMYK, etc.)
    std::vector<uint32_t> raster(w * h);
    if (TIFFReadRGBAImageOriented(tif, w, h, raster.data(), ORIENTATION_TOPLEFT, 0)) {
        full_rgb.resize(w * h * 3);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            uint32_t pixel = raster[i];
            full_rgb[i * 3 + 0] = static_cast<uint8_t>(TIFFGetR(pixel));
            full_rgb[i * 3 + 1] = static_cast<uint8_t>(TIFFGetG(pixel));
            full_rgb[i * 3 + 2] = static_cast<uint8_t>(TIFFGetB(pixel));
        }
        read_success = true;
    } else {
        // Fallback: raw scanline reader for floating-point (32/64-bit float) or unsupported sample depths
        uint16_t bps = 8, spp = 1, sampleformat = SAMPLEFORMAT_UINT, photometric = PHOTOMETRIC_MINISBLACK;
        TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bps);
        TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
        TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLEFORMAT, &sampleformat);
        TIFFGetFieldDefaulted(tif, TIFFTAG_PHOTOMETRIC, &photometric);

        tmsize_t scanline_size = TIFFScanlineSize(tif);
        uint16_t planar = PLANARCONFIG_CONTIG;
        TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar);
        const uint64_t required_row = uint64_t(w) * spp * (bps / 8);
        if (scanline_size > 0 && planar == PLANARCONFIG_CONTIG && spp >= 1 && spp <= 4 &&
            (bps == 8 || bps == 16 || bps == 32 || bps == 64) && required_row <= uint64_t(scanline_size)) {
            std::vector<uint8_t> scanline_buf(scanline_size);
            std::vector<double> raw_values(w * h * std::min<uint16_t>(spp, 4));
            bool ok = true;
            double min_val = 1e30, max_val = -1e30;

            for (uint32_t row = 0; row < h; ++row) {
                if (TIFFReadScanline(tif, scanline_buf.data(), row) < 0) {
                    ok = false;
                    break;
                }
                for (uint32_t col = 0; col < w; ++col) {
                    for (uint16_t s = 0; s < std::min<uint16_t>(spp, 4); ++s) {
                        double val = 0.0;
                        size_t pixel_idx = (col * spp + s);
                        if (sampleformat == SAMPLEFORMAT_IEEEFP) {
                            if (bps == 64) {
                                val = reinterpret_cast<const double*>(scanline_buf.data())[pixel_idx];
                            } else if (bps == 32) {
                                val = reinterpret_cast<const float*>(scanline_buf.data())[pixel_idx];
                            }
                        } else if (sampleformat == SAMPLEFORMAT_INT) {
                            if (bps == 32) {
                                val = reinterpret_cast<const int32_t*>(scanline_buf.data())[pixel_idx];
                            } else if (bps == 16) {
                                val = reinterpret_cast<const int16_t*>(scanline_buf.data())[pixel_idx];
                            } else if (bps == 8) {
                                val = reinterpret_cast<const int8_t*>(scanline_buf.data())[pixel_idx];
                            }
                        } else { // UNSIGNED INT
                            if (bps == 32) {
                                val = reinterpret_cast<const uint32_t*>(scanline_buf.data())[pixel_idx];
                            } else if (bps == 16) {
                                val = reinterpret_cast<const uint16_t*>(scanline_buf.data())[pixel_idx];
                            } else if (bps == 8) {
                                val = reinterpret_cast<const uint8_t*>(scanline_buf.data())[pixel_idx];
                            }
                        }
                        raw_values[(row * w + col) * std::min<uint16_t>(spp, 4) + s] = val;
                        if (std::isfinite(val)) {
                            min_val = std::min(min_val, val);
                            max_val = std::max(max_val, val);
                        }
                    }
                }
            }

            if (ok) {
                full_rgb.resize(w * h * 3);
                double range = max_val - min_val;
                if (range <= 1e-9) range = 1.0;

                for (uint32_t row = 0; row < h; ++row) {
                    for (uint32_t col = 0; col < w; ++col) {
                        size_t src_idx = (row * w + col) * std::min<uint16_t>(spp, 4);
                        size_t dst_idx = (row * w + col) * 3;

                        if (spp == 1 || spp == 2) {
                            double v = raw_values[src_idx];
                            uint8_t byte_val = 0;
                            if (sampleformat == SAMPLEFORMAT_IEEEFP) {
                                if (min_val >= 0.0 && max_val <= 1.0) {
                                    byte_val = static_cast<uint8_t>(std::clamp(v * 255.0, 0.0, 255.0));
                                } else if (min_val >= 0.0 && max_val <= 255.0) {
                                    byte_val = static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
                                } else {
                                    byte_val = static_cast<uint8_t>(std::clamp((v - min_val) / range * 255.0, 0.0, 255.0));
                                }
                            } else if (bps == 16) {
                                byte_val = static_cast<uint8_t>(std::clamp(v / 256.0, 0.0, 255.0));
                            } else if (bps == 32) {
                                byte_val = static_cast<uint8_t>(std::clamp(v / 16777216.0, 0.0, 255.0));
                            } else {
                                byte_val = static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
                            }
                            if (photometric == PHOTOMETRIC_MINISWHITE) {
                                byte_val = 255 - byte_val;
                            }
                            full_rgb[dst_idx + 0] = byte_val;
                            full_rgb[dst_idx + 1] = byte_val;
                            full_rgb[dst_idx + 2] = byte_val;
                        } else if (spp >= 3) {
                            for (int c = 0; c < 3; ++c) {
                                double v = raw_values[src_idx + c];
                                uint8_t byte_val = 0;
                                if (sampleformat == SAMPLEFORMAT_IEEEFP) {
                                    if (min_val >= 0.0 && max_val <= 1.0) {
                                        byte_val = static_cast<uint8_t>(std::clamp(v * 255.0, 0.0, 255.0));
                                    } else if (min_val >= 0.0 && max_val <= 255.0) {
                                        byte_val = static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
                                    } else {
                                        byte_val = static_cast<uint8_t>(std::clamp((v - min_val) / range * 255.0, 0.0, 255.0));
                                    }
                                } else if (bps == 16) {
                                    byte_val = static_cast<uint8_t>(std::clamp(v / 256.0, 0.0, 255.0));
                                } else {
                                    byte_val = static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
                                }
                                full_rgb[dst_idx + c] = byte_val;
                            }
                        }
                    }
                }
                read_success = true;
            }
        }
    }
    TIFFClose(tif);

    if (!read_success) {
        return false;
    }

    if (target_w > 0 && target_h > 0 && (static_cast<int>(w) != target_w || static_cast<int>(h) != target_h)) {
        double ar = static_cast<double>(w) / h;
        int tw = target_w, th = target_h;
        if (w > h) {
            th = std::max(1, static_cast<int>(tw / ar));
        } else {
            tw = std::max(1, static_cast<int>(th * ar));
        }
        rgb_out.resize(tw * th * 3);
        stbir_resize_uint8_linear(full_rgb.data(), w, h, 0, rgb_out.data(), tw, th, 0, STBIR_RGB);
        out_w = tw;
        out_h = th;
    } else {
        rgb_out = std::move(full_rgb);
        out_w = static_cast<int>(w);
        out_h = static_cast<int>(h);
    }

    return true;
}

bool load_png_file(const std::string& filepath, int target_w, int target_h, std::vector<uint8_t>& rgb_out,
                   int& out_w, int& out_h, int* orig_w, int* orig_h, const std::atomic<bool>* cancelled) {
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) return false;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) { fclose(fp); return false; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, nullptr, nullptr); fclose(fp); return false; }
    // Keep owning C++ objects outside the libpng longjmp region.
    std::vector<uint8_t> row, full;
    std::vector<png_bytep> rows;
    std::vector<uint64_t> sums;
    auto close = [&] { png_destroy_read_struct(&png, &info, nullptr); fclose(fp); };
    if (setjmp(png_jmpbuf(png))) { close(); rgb_out.clear(); return false; }
    png_init_io(png, fp);
    png_read_info(png, info);
    const int width = png_get_image_width(png, info), height = png_get_image_height(png, info);
    if (width <= 0 || height <= 0 || width > 1000000 || height > 1000000) { close(); return false; }
    if (orig_w) *orig_w = width;
    if (orig_h) *orig_h = height;
    const auto color = png_get_color_type(png, info);
    if (png_get_bit_depth(png, info) == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && png_get_bit_depth(png, info) < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if ((color & PNG_COLOR_MASK_ALPHA) || png_get_valid(png, info, PNG_INFO_tRNS)) png_set_strip_alpha(png);
    const bool interlaced = png_get_interlace_type(png, info) != PNG_INTERLACE_NONE;
    if (interlaced) png_set_interlace_handling(png);
    png_read_update_info(png, info);
    const size_t row_bytes = png_get_rowbytes(png, info);
    if (row_bytes != size_t(width) * 3) { close(); return false; }
    double scale = target_w > 0 && target_h > 0 ?
        std::min({1.0, double(target_w) / width, double(target_h) / height}) : 1.0;
    out_w = std::max(1, int(width * scale)); out_h = std::max(1, int(height * scale));
    if (uint64_t(out_w) * out_h > 64000000 || (interlaced && uint64_t(width) * height > 32000000)) {
        close(); return false;
    }
    rgb_out.resize(size_t(out_w) * out_h * 3);
    if (interlaced) {
        full.resize(row_bytes * height);
        rows.resize(height);
        for (int y = 0; y < height; ++y) rows[y] = full.data() + size_t(y) * row_bytes;
        png_read_image(png, rows.data());
        stbir_resize_uint8_linear(full.data(), width, height, 0, rgb_out.data(), out_w, out_h, 0, STBIR_RGB);
    } else {
        row.resize(row_bytes);
        sums.resize(size_t(out_w) * 4);
        int output_y = 0;
        auto finish_row = [&] {
            for (int x = 0; x < out_w; ++x) {
                const auto* sum = sums.data() + size_t(x) * 4;
                for (int c = 0; c < 3; ++c)
                    rgb_out[(size_t(output_y) * out_w + x) * 3 + c] = sum[3] ? sum[c] / sum[3] : 0;
            }
            std::fill(sums.begin(), sums.end(), 0);
        };
        for (int y = 0; y < height; ++y) {
            if (cancelled && cancelled->load()) { close(); rgb_out.clear(); return false; }
            const int ty = int(int64_t(y) * out_h / height);
            if (ty != output_y) { finish_row(); output_y = ty; }
            png_read_row(png, row.data(), nullptr);
            for (int x = 0; x < width; ++x) {
                const int tx = int(int64_t(x) * out_w / width);
                auto* sum = sums.data() + size_t(tx) * 4;
                for (int c = 0; c < 3; ++c) sum[c] += row[size_t(x) * 3 + c];
                ++sum[3];
            }
        }
        finish_row();
    }
    png_read_end(png, info);
    close();
    return true;
}

bool read_and_hash_image_bytes(const std::string& filepath, std::vector<uint8_t>& bytes_out,
                               std::string& hash_out, const std::atomic<bool>* cancelled) {
    bytes_out.clear();
    hash_out.clear();
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    const auto vp = parse_virtual_image_path(filepath);
    if (vp.is_virtual) {
        if (vp.kind == ContainerKind::Pdf || vp.kind == ContainerKind::Djvu) return false;
        if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes_out, cancelled) ||
            bytes_out.empty()) {
            bytes_out.clear();
            return false;
        }
    } else {
        constexpr uint64_t MAX_SINGLE_READ_BYTES = 32ULL * 1024 * 1024;
        FileStamp st;
        if (!read_file_stamp(filepath, st) || st.size == 0 || st.size > MAX_SINGLE_READ_BYTES) {
            return false;
        }
        // On spinning HDDs, serialize disk reads per physical device so concurrent
        // thumbnail workers don't thrash the disk head; release before hashing/decoding!
        platform::DeviceReadGuard io_guard(st.device);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

        FILE* fp = fopen(filepath.c_str(), "rb");
        if (!fp) return false;
        platform::advise_sequential_read(fp);
        bytes_out.resize(static_cast<size_t>(st.size));
        size_t total = 0;
        while (total < bytes_out.size()) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                fclose(fp);
                bytes_out.clear();
                return false;
            }
            const size_t chunk = std::min<size_t>(262144, bytes_out.size() - total);
            const size_t got = fread(bytes_out.data() + total, 1, chunk, fp);
            if (got == 0) break;
            total += got;
        }
        const bool ok = !ferror(fp) && total == bytes_out.size();
        fclose(fp);
        io_guard.unlock();
        if (!ok) {
            bytes_out.clear();
            return false;
        }
    }

    XXH128_hash_t hash = XXH3_128bits(bytes_out.data(), bytes_out.size());
    char hash_str[33];
    snprintf(hash_str, sizeof(hash_str), "%016llx%016llx",
             static_cast<unsigned long long>(hash.high64),
             static_cast<unsigned long long>(hash.low64));
    hash_out = hash_str;
    return true;
}

bool compute_file_hash(const std::string& filepath, std::string& hash_out, const std::atomic<bool>* cancelled) {
    hash_out.clear();
    const auto vp = parse_virtual_image_path(filepath);
    if (vp.is_virtual) {
        if (vp.kind == ContainerKind::Pdf) {
            return default_pdf_image_provider().compute_image_hash(vp.container_path, vp.obj_num, hash_out, cancelled);
        }
        if (vp.kind == ContainerKind::Djvu) {
            return default_djvu_image_provider().compute_page_hash(vp.container_path, vp.page, hash_out, cancelled);
        }
        std::vector<uint8_t> bytes;
        if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes, cancelled) ||
            bytes.empty()) {
            return false;
        }
        XXH128_hash_t hash = XXH3_128bits(bytes.data(), bytes.size());
        char hash_str[33];
        snprintf(hash_str, sizeof(hash_str), "%016llx%016llx",
                 (unsigned long long)hash.high64, (unsigned long long)hash.low64);
        hash_out = hash_str;
        return true;
    }

    FileStamp st;
    const uint64_t dev_id = read_file_stamp(filepath, st) ? st.device : 0;
    platform::DeviceReadGuard io_guard(dev_id);
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) return false;
    platform::advise_sequential_read(fp);

    XXH3_state_t* state = XXH3_createState();
    if (!state) {
        fclose(fp);
        return false;
    }
    XXH3_128bits_reset(state);

    char buf[262144];
    size_t bytes_read = 0;
    while (!(cancelled && cancelled->load()) && (bytes_read = fread(buf, 1, sizeof(buf), fp)) > 0) {
        XXH3_128bits_update(state, buf, bytes_read);
    }
    const bool complete = !ferror(fp) && !(cancelled && cancelled->load());
    fclose(fp);
    io_guard.unlock();
    if (!complete) { XXH3_freeState(state); return false; }

    XXH128_hash_t hash = XXH3_128bits_digest(state);
    XXH3_freeState(state);

    char hash_str[33];
    snprintf(hash_str, sizeof(hash_str), "%016llx%016llx",
             (unsigned long long)hash.high64, (unsigned long long)hash.low64);
    hash_out = hash_str;
    return true;
}

// Local Variables:
// tab-width: 8
// mode: C++
// c-basic-offset: 4
// indent-tabs-mode: t
// c-file-style: "stroustrup"
// End:
// ex: shiftwidth=4 tabstop=8 cino=N-s


#include <sys/stat.h>

bool read_file_stamp(const std::string& path, FileStamp& stamp) {
    stamp = {};
    const auto vp = parse_virtual_image_path(path);
    const std::string& target = vp.is_virtual ? vp.container_path : path;
    struct stat info{};
    if (stat(target.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return false;
    stamp.device = info.st_dev;
    stamp.inode = info.st_ino;
    stamp.size = info.st_size;
#if defined(__APPLE__)
    stamp.modified_ns = int64_t(info.st_mtimespec.tv_sec) * 1000000000LL + info.st_mtimespec.tv_nsec;
    stamp.changed_ns = int64_t(info.st_ctimespec.tv_sec) * 1000000000LL + info.st_ctimespec.tv_nsec;
#else
    stamp.modified_ns = int64_t(info.st_mtim.tv_sec) * 1000000000LL + info.st_mtim.tv_nsec;
    stamp.changed_ns = int64_t(info.st_ctim.tv_sec) * 1000000000LL + info.st_ctim.tv_nsec;
#endif
    stamp.valid = true;
    return true;
}

std::string normalize_path(const std::string& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    return error ? std::filesystem::path(path).lexically_normal().string() : absolute.lexically_normal().string();
}

bool path_is_within(const std::string& path, const std::string& directory) {
    const auto p = std::filesystem::path(path).lexically_normal();
    const auto root = std::filesystem::path(directory).lexically_normal();
    auto pi = p.begin();
    for (auto ri = root.begin(); ri != root.end(); ++ri) {
        if (ri->empty()) continue; // trailing directory separators do not add a component
        if (pi == p.end() || *pi != *ri) return false;
        ++pi;
    }
    return true;
}

struct DecoderJpegError {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
    const char* filepath = nullptr;
};

static void decoder_jpeg_error(j_common_ptr cinfo) {
    DecoderJpegError* myerr = (DecoderJpegError*)cinfo->err;
    char buffer[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, buffer);
    if (myerr && myerr->filepath && myerr->filepath[0] != '\0') {
        fprintf(stderr, "JPEG [%s]: %s\n", myerr->filepath, buffer);
    } else {
        fprintf(stderr, "JPEG error: %s\n", buffer);
    }
    longjmp(myerr->setjmp_buffer, 1);
}

static void decoder_jpeg_message(j_common_ptr cinfo) {
    DecoderJpegError* myerr = (DecoderJpegError*)cinfo->err;
    char buffer[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, buffer);
    if (myerr && myerr->filepath && myerr->filepath[0] != '\0') {
        fprintf(stderr, "JPEG [%s]: %s\n", myerr->filepath, buffer);
    } else {
        fprintf(stderr, "JPEG: %s\n", buffer);
    }
}

bool load_jpeg_scaled(const std::string& filepath, int target_w, int target_h, std::vector<uint8_t>& rgb_data, int& out_w, int& out_h, int* orig_w, int* orig_h) {
    FILE* infile = fopen(filepath.c_str(), "rb");
    if (!infile) return false;

    // Check header
    unsigned char header[2];
    if (fread(header, 1, 2, infile) != 2 || header[0] != 0xFF || header[1] != 0xD8) {
        fclose(infile);
        return false;
    }
    rewind(infile);

    jpeg_decompress_struct cinfo{};
    struct DecoderJpegError jerr;
    jerr.filepath = filepath.c_str();
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = decoder_jpeg_error;
    jerr.pub.output_message = decoder_jpeg_message;

    // Simple setjmp error handling to avoid exit() on corruption
    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        fclose(infile);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, infile);
    jpeg_read_header(&cinfo, TRUE);

    if (orig_w) *orig_w = cinfo.image_width;
    if (orig_h) *orig_h = cinfo.image_height;

    // Calculate optimal scaling factor (1/1, 1/2, 1/4, 1/8)
    if (target_w <= 0) target_w = cinfo.image_width;
    if (target_h <= 0) target_h = cinfo.image_height;
    unsigned int scale = 1;
    while (scale < 8 &&
           (cinfo.image_width / (scale * 2)) >= static_cast<unsigned int>(target_w) &&
           (cinfo.image_height / (scale * 2)) >= static_cast<unsigned int>(target_h)) {
        scale *= 2;
    }

    cinfo.scale_num = 1;
    cinfo.scale_denom = scale;
    bool is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    if (is_cmyk) {
        cinfo.out_color_space = JCS_CMYK;
    } else {
        cinfo.out_color_space = JCS_RGB;
    }

    // Fast decoding parameters suitable for thumbnails
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;

    jpeg_calc_output_dimensions(&cinfo);
    if (uint64_t(cinfo.output_width) * cinfo.output_height > 64000000) {
        jpeg_destroy_decompress(&cinfo); fclose(infile); return false;
    }
    jpeg_start_decompress(&cinfo);

    out_w = cinfo.output_width;
    out_h = cinfo.output_height;
    int channels = cinfo.output_components;

    rgb_data.resize(size_t(out_w) * out_h * channels);
    const size_t row_stride = static_cast<size_t>(out_w) * channels;

    while (cinfo.output_scanline < cinfo.output_height) {
        unsigned char* row = rgb_data.data() + static_cast<size_t>(cinfo.output_scanline) * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(infile);

    if (is_cmyk && channels == 4) {
        std::vector<uint8_t> rgb_converted(out_w * out_h * 3);
        for (size_t i = 0; i < (size_t)out_w * out_h; i++) {
            uint8_t c = rgb_data[i * 4 + 0];
            uint8_t m = rgb_data[i * 4 + 1];
            uint8_t y = rgb_data[i * 4 + 2];
            uint8_t k = rgb_data[i * 4 + 3];
            rgb_converted[i * 3 + 0] = (c * k) / 255;
            rgb_converted[i * 3 + 1] = (m * k) / 255;
            rgb_converted[i * 3 + 2] = (y * k) / 255;
        }
        rgb_data = std::move(rgb_converted);
    } else if (channels == 1) {
        std::vector<uint8_t> rgb_converted(out_w * out_h * 3);
        for (size_t i = 0; i < (size_t)out_w * out_h; i++) {
            uint8_t g = rgb_data[i];
            rgb_converted[i * 3 + 0] = g;
            rgb_converted[i * 3 + 1] = g;
            rgb_converted[i * 3 + 2] = g;
        }
        rgb_data = std::move(rgb_converted);
    }

    return true;
}


namespace {

void silence_libtiff_once() {
    static std::once_flag once;
    std::call_once(once, []() {
        TIFFSetWarningHandler(nullptr);
        TIFFSetErrorHandler(nullptr);
    });
}

// Parse JPEG SOF0..SOF15 image dimensions directly from an in-memory buffer.
bool parse_jpeg_sof_dimensions(const uint8_t* data, size_t size, int& w_out, int& h_out) {
    if (!data || size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t pos = 2;
    while (pos + 4 <= size) {
        while (pos < size && data[pos] != 0xFF) ++pos;
        while (pos < size && data[pos] == 0xFF) ++pos;
        if (pos >= size) return false;
        const uint8_t marker = data[pos++];
        if (marker == 0xD9 || marker == 0xDA) return false; // EOI or SOS before SOF
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue; // Standalone markers
        if (pos + 2 > size) return false;
        const uint16_t seg_len = (static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1];
        if (seg_len < 2 || pos + seg_len > size) return false;
        // SOF0..SOF3, SOF5..SOF7, SOF9..SOF11, SOF13..SOF15
        const bool is_sof =
            (marker >= 0xC0 && marker <= 0xC3) ||
            (marker >= 0xC5 && marker <= 0xC7) ||
            (marker >= 0xC9 && marker <= 0xCB) ||
            (marker >= 0xCD && marker <= 0xCF);
        if (is_sof && seg_len >= 7) {
            h_out = (static_cast<int>(data[pos + 3]) << 8) | data[pos + 4];
            w_out = (static_cast<int>(data[pos + 5]) << 8) | data[pos + 6];
            return w_out > 0 && h_out > 0;
        }
        pos += seg_len;
    }
    return false;
}

struct TiffMemReadBuf {
    const uint8_t* data = nullptr;
    size_t size = 0;
    toff_t pos = 0;
};

tmsize_t tiff_mem_read(thandle_t h, void* ptr, tmsize_t sz) {
    auto* b = static_cast<TiffMemReadBuf*>(h);
    if (b->pos >= b->size) return 0;
    const tmsize_t avail = static_cast<tmsize_t>(b->size - b->pos);
    const tmsize_t n = std::min(sz, avail);
    std::memcpy(ptr, b->data + b->pos, static_cast<size_t>(n));
    b->pos += static_cast<toff_t>(n);
    return n;
}
tmsize_t tiff_mem_write(thandle_t, void*, tmsize_t) { return -1; }
toff_t tiff_mem_seek(thandle_t h, toff_t off, int whence) {
    auto* b = static_cast<TiffMemReadBuf*>(h);
    if (whence == SEEK_SET) b->pos = off;
    else if (whence == SEEK_CUR) b->pos += off;
    else if (whence == SEEK_END) b->pos = b->size + off;
    return b->pos;
}
int tiff_mem_close(thandle_t) { return 0; }
toff_t tiff_mem_size(thandle_t h) { return static_cast<TiffMemReadBuf*>(h)->size; }

struct PngMemReadBuf {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

void png_mem_read_fn(png_structp png, png_bytep out, png_size_t len) {
    auto* b = static_cast<PngMemReadBuf*>(png_get_io_ptr(png));
    if (!b || b->pos + len > b->size) {
        png_error(png, "Unexpected EOF in memory PNG");
        return;
    }
    std::memcpy(out, b->data + b->pos, len);
    b->pos += len;
}

bool load_jpeg_memory_scaled(const uint8_t* data, size_t size, int target_w, int target_h,
                             std::vector<uint8_t>& rgb_data, int& out_w, int& out_h) {
    if (!data || size < 2 || data[0] != 0xFF || data[1] != 0xD8) return false;
    jpeg_decompress_struct cinfo{};
    struct DecoderJpegError jerr;
    jerr.filepath = nullptr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = decoder_jpeg_error;
    jerr.pub.output_message = decoder_jpeg_message;
    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, size);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    if (target_w <= 0) target_w = static_cast<int>(cinfo.image_width);
    if (target_h <= 0) target_h = static_cast<int>(cinfo.image_height);
    unsigned int scale = 1;
    while (scale < 8 &&
           (cinfo.image_width / (scale * 2)) >= static_cast<unsigned int>(target_w) &&
           (cinfo.image_height / (scale * 2)) >= static_cast<unsigned int>(target_h)) {
        scale *= 2;
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = scale;
    const bool is_cmyk = (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK);
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;
    jpeg_calc_output_dimensions(&cinfo);
    if (uint64_t(cinfo.output_width) * cinfo.output_height > 64000000ULL) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jpeg_start_decompress(&cinfo);
    out_w = static_cast<int>(cinfo.output_width);
    out_h = static_cast<int>(cinfo.output_height);
    const int channels = cinfo.output_components;
    rgb_data.resize(size_t(out_w) * out_h * channels);
    const size_t row_stride = static_cast<size_t>(out_w) * channels;
    while (cinfo.output_scanline < cinfo.output_height) {
        unsigned char* row = rgb_data.data() + static_cast<size_t>(cinfo.output_scanline) * row_stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    if (is_cmyk && channels == 4) {
        std::vector<uint8_t> rgb(size_t(out_w) * out_h * 3);
        for (size_t i = 0; i < size_t(out_w) * out_h; ++i) {
            const uint8_t c = rgb_data[i * 4 + 0];
            const uint8_t m = rgb_data[i * 4 + 1];
            const uint8_t y = rgb_data[i * 4 + 2];
            const uint8_t k = rgb_data[i * 4 + 3];
            rgb[i * 3 + 0] = static_cast<uint8_t>((c * k) / 255);
            rgb[i * 3 + 1] = static_cast<uint8_t>((m * k) / 255);
            rgb[i * 3 + 2] = static_cast<uint8_t>((y * k) / 255);
        }
        rgb_data = std::move(rgb);
    } else if (channels == 1) {
        std::vector<uint8_t> rgb(size_t(out_w) * out_h * 3);
        for (size_t i = 0; i < size_t(out_w) * out_h; ++i) {
            const uint8_t g = rgb_data[i];
            rgb[i * 3 + 0] = g;
            rgb[i * 3 + 1] = g;
            rgb[i * 3 + 2] = g;
        }
        rgb_data = std::move(rgb);
    }
    return true;
}

bool load_png_memory(const uint8_t* data, size_t size, int target_w, int target_h,
                     std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                     const std::atomic<bool>* cancelled) {
    if (!data || size < 8 || png_sig_cmp(data, 0, 8)) return false;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, nullptr, nullptr); return false; }

    PngMemReadBuf buf{data, size, 0};
    std::vector<uint8_t> row_buf;
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }
    png_set_read_fn(png, &buf, png_mem_read_fn);
    png_read_info(png, info);

    const int w = static_cast<int>(png_get_image_width(png, info));
    const int h = static_cast<int>(png_get_image_height(png, info));
    if (w <= 0 || h <= 0) { png_destroy_read_struct(&png, &info, nullptr); return false; }

    const png_byte color = png_get_color_type(png, info);
    const png_byte depth = png_get_bit_depth(png, info);
    if (depth == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if ((color & PNG_COLOR_MASK_ALPHA) || png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_color_16 bg{0, 255, 255, 255, 255};
        png_set_background(png, &bg, PNG_BACKGROUND_GAMMA_SCREEN, 0, 1.0);
    }
    png_read_update_info(png, info);

    const bool can_stream = (png_get_interlace_type(png, info) == PNG_INTERLACE_NONE);
    const bool want_scale = (target_w > 0 && target_h > 0 && (w > target_w || h > target_h));

    if (can_stream && want_scale) {
        const double sc = std::min(double(target_w) / w, double(target_h) / h);
        const int tw = std::max(1, static_cast<int>(std::round(w * sc)));
        const int th = std::max(1, static_cast<int>(std::round(h * sc)));
        rgb_out.assign(size_t(tw) * th * 3, 0);
        row_buf.resize(size_t(w) * 3);

        std::vector<int> x_to_tx(static_cast<size_t>(w));
        for (int x = 0; x < w; ++x) {
            x_to_tx[x] = std::min(tw - 1, static_cast<int>((int64_t(x) * tw) / w));
        }
        std::vector<uint64_t> acc_r(size_t(tw), 0), acc_g(size_t(tw), 0), acc_b(size_t(tw), 0);
        std::vector<uint32_t> cnt(size_t(tw), 0);
        int cur_ty = 0;
        auto flush = [&](int ty) {
            uint8_t* dst = rgb_out.data() + size_t(ty) * tw * 3;
            for (int tx = 0; tx < tw; ++tx) {
                uint32_t c = cnt[tx];
                if (c) {
                    dst[tx * 3 + 0] = static_cast<uint8_t>((acc_r[tx] + c / 2) / c);
                    dst[tx * 3 + 1] = static_cast<uint8_t>((acc_g[tx] + c / 2) / c);
                    dst[tx * 3 + 2] = static_cast<uint8_t>((acc_b[tx] + c / 2) / c);
                }
            }
            std::fill(acc_r.begin(), acc_r.end(), 0);
            std::fill(acc_g.begin(), acc_g.end(), 0);
            std::fill(acc_b.begin(), acc_b.end(), 0);
            std::fill(cnt.begin(), cnt.end(), 0);
        };
        for (int y = 0; y < h; ++y) {
            if ((y & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
                png_destroy_read_struct(&png, &info, nullptr);
                return false;
            }
            png_read_row(png, row_buf.data(), nullptr);
            const int ty = std::min(th - 1, static_cast<int>((int64_t(y) * th) / h));
            if (ty != cur_ty) { flush(cur_ty); cur_ty = ty; }
            for (int x = 0; x < w; ++x) {
                const int tx = x_to_tx[x];
                acc_r[tx] += row_buf[size_t(x) * 3 + 0];
                acc_g[tx] += row_buf[size_t(x) * 3 + 1];
                acc_b[tx] += row_buf[size_t(x) * 3 + 2];
                cnt[tx] += 1;
            }
        }
        flush(cur_ty);
        png_read_end(png, info);
        png_destroy_read_struct(&png, &info, nullptr);
        out_w = tw;
        out_h = th;
        return true;
    }

    if (uint64_t(w) * h > 64000000ULL) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }
    rgb_out.resize(size_t(w) * h * 3);
    std::vector<png_bytep> rows(static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) rows[y] = rgb_out.data() + size_t(y) * w * 3;
    png_read_image(png, rows.data());
    png_read_end(png, info);
    png_destroy_read_struct(&png, &info, nullptr);
    out_w = w;
    out_h = h;
    return true;
}

bool load_webp_memory(const uint8_t* data, size_t size, int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    return decode_webp_buffer_scaled(data, size, target_w, target_h, rgb_out, out_w, out_h);
}

bool load_tiff_memory(const uint8_t* data, size_t size, int target_w, int target_h,
                      std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                      const std::atomic<bool>* cancelled) {
    TiffMemReadBuf buf{data, size, 0};
    silence_libtiff_once();
    TIFF* tif = TIFFClientOpen("mem_tif", "rm", &buf, tiff_mem_read, tiff_mem_write,
                               tiff_mem_seek, tiff_mem_close, tiff_mem_size, nullptr, nullptr);
    if (!tif) return false;
    uint32_t w = 0, h = 0;
    TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w);
    TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h);
    if (w == 0 || h == 0) {
        TIFFClose(tif);
        return false;
    }
    if (target_w > 0 && target_h > 0 && (w > static_cast<uint32_t>(target_w) || h > static_cast<uint32_t>(target_h))) {
        if (load_tiff_scaled_streaming(tif, w, h, target_w, target_h, rgb_out, out_w, out_h, cancelled)) {
            TIFFClose(tif);
            return true;
        }
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            TIFFClose(tif);
            return false;
        }
    }
    if (uint64_t(w) * h > 32000000ULL) {
        TIFFClose(tif);
        return false;
    }
    std::vector<uint32_t> raster(size_t(w) * h);
    const int ok = TIFFReadRGBAImageOriented(tif, w, h, raster.data(), ORIENTATION_TOPLEFT, 0);
    TIFFClose(tif);
    if (!ok) return false;

    out_w = static_cast<int>(w);
    out_h = static_cast<int>(h);
    rgb_out.resize(size_t(w) * h * 3);
    for (size_t i = 0; i < size_t(w) * h; ++i) {
        const uint32_t px = raster[i];
        rgb_out[i * 3 + 0] = static_cast<uint8_t>(TIFFGetR(px));
        rgb_out[i * 3 + 1] = static_cast<uint8_t>(TIFFGetG(px));
        rgb_out[i * 3 + 2] = static_cast<uint8_t>(TIFFGetB(px));
    }
    return true;
}

struct UncompressedBmpInfo {
    uint32_t data_offset = 0;
    int width = 0;
    int height = 0;
    bool top_down = false;
    uint16_t bpp = 0;
    size_t row_stride = 0;
};

bool parse_uncompressed_bmp_header(const uint8_t* h, size_t sz, UncompressedBmpInfo& out) {
    if (!h || sz < 54 || h[0] != 'B' || h[1] != 'M') return false;
    auto rd16 = [&](size_t o) -> uint16_t { return static_cast<uint16_t>(h[o]) | (static_cast<uint16_t>(h[o + 1]) << 8); };
    auto rd32 = [&](size_t o) -> uint32_t {
        return static_cast<uint32_t>(h[o]) | (static_cast<uint32_t>(h[o + 1]) << 8) |
               (static_cast<uint32_t>(h[o + 2]) << 16) | (static_cast<uint32_t>(h[o + 3]) << 24);
    };
    const uint32_t data_off = rd32(10);
    const uint32_t dib_sz = rd32(14);
    if (dib_sz < 40 || data_off < 54) return false;
    const int32_t bw = static_cast<int32_t>(rd32(18));
    const int32_t bh = static_cast<int32_t>(rd32(22));
    const uint16_t planes = rd16(26);
    const uint16_t bpp = rd16(28);
    const uint32_t comp = rd32(30);
    if (bw <= 0 || bh == 0 || bh == INT32_MIN || planes != 1 || comp != 0) return false;
    if (bpp != 24 && bpp != 32) return false;
    const int abs_h = std::abs(bh);
    if (bw > 1000000 || abs_h > 1000000) return false;
    const size_t bytes_pp = bpp / 8;
    const size_t row_stride = ((static_cast<size_t>(bw) * bytes_pp) + 3u) & ~size_t(3);
    out.data_offset = data_off;
    out.width = bw;
    out.height = abs_h;
    out.top_down = (bh < 0);
    out.bpp = bpp;
    out.row_stride = row_stride;
    return true;
}

bool load_bmp_scaled_streaming_file(const std::string& path, int target_w, int target_h,
                                    std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                                    const std::atomic<bool>* cancelled) {
    if (target_w <= 0 || target_h <= 0) return false;
    FILE* fp = fopen(path.c_str(), "rb");
    if (!fp) return false;
    platform::advise_sequential_read(fp);
    uint8_t hdr[54];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) { fclose(fp); return false; }
    UncompressedBmpInfo info;
    if (!parse_uncompressed_bmp_header(hdr, sizeof(hdr), info)) { fclose(fp); return false; }
    if (info.width <= target_w && info.height <= target_h) { fclose(fp); return false; }

    const double sc = std::min(static_cast<double>(target_w) / info.width,
                               static_cast<double>(target_h) / info.height);
    const int dw = std::max(1, static_cast<int>(std::llround(info.width * sc)));
    const int dh = std::max(1, static_cast<int>(std::llround(info.height * sc)));
    if (static_cast<uint64_t>(dw) * dh > 16000000ULL) { fclose(fp); return false; }

    if (fseeko(fp, static_cast<off_t>(info.data_offset), SEEK_SET) != 0) { fclose(fp); return false; }
    std::vector<uint32_t> acc(static_cast<size_t>(dw) * dh * 4, 0);
    std::vector<uint8_t> row(info.row_stride);
    const int step = info.bpp / 8;

    for (int fy = 0; fy < info.height; ++fy) {
        if ((fy & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) {
            fclose(fp);
            return false;
        }
        if (fread(row.data(), 1, info.row_stride, fp) != info.row_stride) {
            fclose(fp);
            return false;
        }
        const int src_y = info.top_down ? fy : (info.height - 1 - fy);
        const int ty = std::min(dh - 1, static_cast<int>((static_cast<uint64_t>(src_y) * dh) / info.height));
        uint32_t* drow = acc.data() + static_cast<size_t>(ty) * dw * 4;
        for (int x = 0; x < info.width; ++x) {
            const int tx = std::min(dw - 1, static_cast<int>((static_cast<uint64_t>(x) * dw) / info.width));
            uint32_t* s = drow + static_cast<size_t>(tx) * 4;
            const uint8_t* p = row.data() + static_cast<size_t>(x) * step;
            s[0] += p[2]; // R
            s[1] += p[1]; // G
            s[2] += p[0]; // B
            s[3] += 1;
        }
    }
    fclose(fp);

    rgb_out.resize(static_cast<size_t>(dw) * dh * 3);
    for (size_t i = 0; i < static_cast<size_t>(dw) * dh; ++i) {
        const uint32_t c = acc[i * 4 + 3];
        if (c > 0) {
            rgb_out[i * 3 + 0] = static_cast<uint8_t>((acc[i * 4 + 0] + c / 2) / c);
            rgb_out[i * 3 + 1] = static_cast<uint8_t>((acc[i * 4 + 1] + c / 2) / c);
            rgb_out[i * 3 + 2] = static_cast<uint8_t>((acc[i * 4 + 2] + c / 2) / c);
        } else {
            rgb_out[i * 3 + 0] = rgb_out[i * 3 + 1] = rgb_out[i * 3 + 2] = 0;
        }
    }
    out_w = dw;
    out_h = dh;
    return true;
}

bool load_bmp_scaled_streaming_memory(const uint8_t* data, size_t size, int target_w, int target_h,
                                      std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                                      const std::atomic<bool>* cancelled) {
    if (!data || target_w <= 0 || target_h <= 0) return false;
    UncompressedBmpInfo info;
    if (!parse_uncompressed_bmp_header(data, size, info)) return false;
    if (info.width <= target_w && info.height <= target_h) return false;
    if (static_cast<uint64_t>(info.data_offset) + static_cast<uint64_t>(info.height) * info.row_stride > size) {
        return false;
    }

    const double sc = std::min(static_cast<double>(target_w) / info.width,
                               static_cast<double>(target_h) / info.height);
    const int dw = std::max(1, static_cast<int>(std::llround(info.width * sc)));
    const int dh = std::max(1, static_cast<int>(std::llround(info.height * sc)));
    if (static_cast<uint64_t>(dw) * dh > 16000000ULL) return false;

    std::vector<uint32_t> acc(static_cast<size_t>(dw) * dh * 4, 0);
    const int step = info.bpp / 8;
    for (int fy = 0; fy < info.height; ++fy) {
        if ((fy & 63) == 0 && cancelled && cancelled->load(std::memory_order_relaxed)) return false;
        const uint8_t* row = data + info.data_offset + static_cast<size_t>(fy) * info.row_stride;
        const int src_y = info.top_down ? fy : (info.height - 1 - fy);
        const int ty = std::min(dh - 1, static_cast<int>((static_cast<uint64_t>(src_y) * dh) / info.height));
        uint32_t* drow = acc.data() + static_cast<size_t>(ty) * dw * 4;
        for (int x = 0; x < info.width; ++x) {
            const int tx = std::min(dw - 1, static_cast<int>((static_cast<uint64_t>(x) * dw) / info.width));
            uint32_t* s = drow + static_cast<size_t>(tx) * 4;
            const uint8_t* p = row + static_cast<size_t>(x) * step;
            s[0] += p[2];
            s[1] += p[1];
            s[2] += p[0];
            s[3] += 1;
        }
    }

    rgb_out.resize(static_cast<size_t>(dw) * dh * 3);
    for (size_t i = 0; i < static_cast<size_t>(dw) * dh; ++i) {
        const uint32_t c = acc[i * 4 + 3];
        if (c > 0) {
            rgb_out[i * 3 + 0] = static_cast<uint8_t>((acc[i * 4 + 0] + c / 2) / c);
            rgb_out[i * 3 + 1] = static_cast<uint8_t>((acc[i * 4 + 1] + c / 2) / c);
            rgb_out[i * 3 + 2] = static_cast<uint8_t>((acc[i * 4 + 2] + c / 2) / c);
        } else {
            rgb_out[i * 3 + 0] = rgb_out[i * 3 + 1] = rgb_out[i * 3 + 2] = 0;
        }
    }
    out_w = dw;
    out_h = dh;
    return true;
}

#ifdef PICEXPLORE_HAVE_OPENJPEG
struct UtilsOpjMemStream {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

static OPJ_SIZE_T utils_opj_mem_read(void* out_buf, OPJ_SIZE_T nb_bytes, void* user_data) {
    auto* m = static_cast<UtilsOpjMemStream*>(user_data);
    if (m->pos >= m->size) return static_cast<OPJ_SIZE_T>(-1);
    const size_t avail = m->size - m->pos;
    const size_t to_read = std::min<size_t>(avail, nb_bytes);
    if (to_read == 0) return static_cast<OPJ_SIZE_T>(-1);
    std::memcpy(out_buf, m->data + m->pos, to_read);
    m->pos += to_read;
    return to_read;
}

static OPJ_OFF_T utils_opj_mem_skip(OPJ_OFF_T nb_bytes, void* user_data) {
    auto* m = static_cast<UtilsOpjMemStream*>(user_data);
    if (nb_bytes < 0) {
        const size_t back = static_cast<size_t>(-nb_bytes);
        m->pos = (back > m->pos) ? 0 : (m->pos - back);
        return nb_bytes;
    }
    const size_t fwd = static_cast<size_t>(nb_bytes);
    if (m->pos + fwd > m->size) {
        m->pos = m->size;
        return -1;
    }
    m->pos += fwd;
    return nb_bytes;
}

static OPJ_BOOL utils_opj_mem_seek(OPJ_OFF_T nb_bytes, void* user_data) {
    auto* m = static_cast<UtilsOpjMemStream*>(user_data);
    if (nb_bytes < 0 || static_cast<size_t>(nb_bytes) > m->size) return OPJ_FALSE;
    m->pos = static_cast<size_t>(nb_bytes);
    return OPJ_TRUE;
}

static bool detect_jp2_format(const uint8_t* data, size_t size, OPJ_CODEC_FORMAT& fmt) {
    if (!data) return false;
    static constexpr uint8_t JP2_SIG[12] = {0x00,0x00,0x00,0x0C,0x6A,0x50,0x20,0x20,0x0D,0x0A,0x87,0x0A};
    if (size >= 12 && std::memcmp(data, JP2_SIG, 12) == 0) {
        fmt = OPJ_CODEC_JP2;
        return true;
    }
    if (size >= 4 && data[0] == 0xFF && data[1] == 0x4F && data[2] == 0xFF && data[3] == 0x51) {
        fmt = OPJ_CODEC_J2K;
        return true;
    }
    return false;
}

static bool utils_opj_image_to_rgb(const opj_image_t* img, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    if (!img || img->numcomps < 1) return false;
    const int w = static_cast<int>(img->comps[0].w);
    const int h = static_cast<int>(img->comps[0].h);
    if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * h > 64000000ULL) return false;

    auto comp_u8 = [&](int comp_idx, int x, int y) -> uint8_t {
        const auto& c = img->comps[comp_idx];
        const int cx = (c.dx > 1) ? (x / static_cast<int>(c.dx)) : x;
        const int cy = (c.dy > 1) ? (y / static_cast<int>(c.dy)) : y;
        const int sx = std::clamp(cx, 0, static_cast<int>(c.w) - 1);
        const int sy = std::clamp(cy, 0, static_cast<int>(c.h) - 1);
        int32_t v = c.data[static_cast<size_t>(sy) * c.w + sx];
        if (c.sgnd) v += (1 << (c.prec - 1));
        if (c.prec > 8) v >>= (c.prec - 8);
        else if (c.prec < 8 && c.prec > 0) v = (v * 255) / ((1 << c.prec) - 1);
        return static_cast<uint8_t>(std::clamp(v, 0, 255));
    };

    out_w = w;
    out_h = h;
    rgb_out.resize(static_cast<size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y) {
        uint8_t* dst = rgb_out.data() + static_cast<size_t>(y) * w * 3;
        if (img->numcomps == 1) {
            for (int x = 0; x < w; ++x) {
                uint8_t g = comp_u8(0, x, y);
                dst[x * 3 + 0] = dst[x * 3 + 1] = dst[x * 3 + 2] = g;
            }
        } else if (img->numcomps == 2) {
            for (int x = 0; x < w; ++x) {
                uint8_t g = comp_u8(0, x, y);
                uint8_t a = comp_u8(1, x, y);
                uint8_t bl = static_cast<uint8_t>((int(g) * a + 255 * (255 - a)) / 255);
                dst[x * 3 + 0] = dst[x * 3 + 1] = dst[x * 3 + 2] = bl;
            }
        } else if (img->numcomps == 4 && img->color_space == OPJ_CLRSPC_CMYK) {
            for (int x = 0; x < w; ++x) {
                int c = comp_u8(0, x, y), m = comp_u8(1, x, y), yv = comp_u8(2, x, y), k = comp_u8(3, x, y);
                dst[x * 3 + 0] = static_cast<uint8_t>(((255 - c) * (255 - k)) / 255);
                dst[x * 3 + 1] = static_cast<uint8_t>(((255 - m) * (255 - k)) / 255);
                dst[x * 3 + 2] = static_cast<uint8_t>(((255 - yv) * (255 - k)) / 255);
            }
        } else {
            const bool has_alpha = (img->numcomps == 4);
            for (int x = 0; x < w; ++x) {
                uint8_t r = comp_u8(0, x, y), g = comp_u8(1, x, y), b = comp_u8(2, x, y);
                if (has_alpha) {
                    uint8_t a = comp_u8(3, x, y);
                    r = static_cast<uint8_t>((int(r) * a + 255 * (255 - a)) / 255);
                    g = static_cast<uint8_t>((int(g) * a + 255 * (255 - a)) / 255);
                    b = static_cast<uint8_t>((int(b) * a + 255 * (255 - a)) / 255);
                }
                dst[x * 3 + 0] = r; dst[x * 3 + 1] = g; dst[x * 3 + 2] = b;
            }
        }
    }
    return true;
}

static bool probe_jp2_stream(opj_stream_t* stream, OPJ_CODEC_FORMAT fmt, int& out_w, int& out_h) {
    if (!stream) return false;
    opj_codec_t* codec = opj_create_decompress(fmt);
    if (!codec) return false;
    opj_set_info_handler(codec, nullptr, nullptr);
    opj_set_warning_handler(codec, nullptr, nullptr);
    opj_set_error_handler(codec, nullptr, nullptr);
    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    opj_image_t* img = nullptr;
    bool ok = opj_setup_decoder(codec, &params) && opj_read_header(stream, codec, &img) && img && img->numcomps >= 1;
    if (ok) {
        const OPJ_UINT32 w = (img->x1 > img->x0) ? (img->x1 - img->x0) : img->comps[0].w;
        const OPJ_UINT32 h = (img->y1 > img->y0) ? (img->y1 - img->y0) : img->comps[0].h;
        if (w > 0 && h > 0 && w <= INT_MAX && h <= INT_MAX) {
            out_w = static_cast<int>(w);
            out_h = static_cast<int>(h);
        } else {
            ok = false;
        }
    }
    if (img) opj_image_destroy(img);
    opj_destroy_codec(codec);
    return ok;
}

template <typename MakeStream>
static bool decode_jp2_impl(const MakeStream& make_stream,
                            OPJ_CODEC_FORMAT fmt, int target_w, int target_h,
                            std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                            const std::atomic<bool>* cancelled) {
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    auto open_hdr = [&](opj_stream_t*& st, opj_codec_t*& codec, opj_image_t*& img) -> bool {
        st = make_stream();
        if (!st) return false;
        codec = opj_create_decompress(fmt);
        if (!codec) { opj_stream_destroy(st); st = nullptr; return false; }
        opj_set_info_handler(codec, nullptr, nullptr);
        opj_set_warning_handler(codec, nullptr, nullptr);
        opj_set_error_handler(codec, nullptr, nullptr);
        opj_dparameters_t params;
        opj_set_default_decoder_parameters(&params);
        if (!opj_setup_decoder(codec, &params) || !opj_read_header(st, codec, &img) || !img || img->numcomps < 1) {
            if (img) { opj_image_destroy(img); img = nullptr; }
            opj_destroy_codec(codec); codec = nullptr;
            opj_stream_destroy(st); st = nullptr;
            return false;
        }
        return true;
    };

    opj_stream_t* st = nullptr;
    opj_codec_t* codec = nullptr;
    opj_image_t* img = nullptr;
    if (!open_hdr(st, codec, img)) return false;

    const OPJ_INT32 x0 = static_cast<OPJ_INT32>(img->x0);
    const OPJ_INT32 y0 = static_cast<OPJ_INT32>(img->y0);
    const OPJ_INT32 x1 = static_cast<OPJ_INT32>(img->x1);
    const OPJ_INT32 y1 = static_cast<OPJ_INT32>(img->y1);
    const int fw = static_cast<int>(x1 - x0);
    const int fh = static_cast<int>(y1 - y0);

    // Step 1: Try OpenJPEG native wavelet resolution reduction (cp_reduce / resolution factor)
    // stepping down if a codestream has fewer decomposition levels than requested.
    OPJ_UINT32 max_want = 0;
    if (target_w > 0 && target_h > 0 && fw > 0 && fh > 0) {
        int rw = fw, rh = fh;
        while (max_want < 7 && (rw / 2) >= target_w && (rh / 2) >= target_h) {
            rw /= 2; rh /= 2; ++max_want;
        }
    }

    bool need_stream = false;
    for (int try_r = static_cast<int>(max_want); try_r >= 0; --try_r) {
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            if (img) opj_image_destroy(img);
            if (codec) opj_destroy_codec(codec);
            if (st) opj_stream_destroy(st);
            return false;
        }
        if (!st && !open_hdr(st, codec, img)) break;

        const uint64_t rw = (static_cast<uint64_t>(fw) + ((1ULL << try_r) - 1)) >> try_r;
        const uint64_t rh = (static_cast<uint64_t>(fh) + ((1ULL << try_r) - 1)) >> try_r;
        if (rw * rh > 64000000ULL) {
            need_stream = (target_w > 0 && target_h > 0);
            opj_image_destroy(img); img = nullptr;
            opj_destroy_codec(codec); codec = nullptr;
            opj_stream_destroy(st); st = nullptr;
            break;
        }

        bool res_ok = (try_r == 0) || (opj_set_decoded_resolution_factor(codec, static_cast<OPJ_UINT32>(try_r)) == OPJ_TRUE);
        bool ok = res_ok && opj_decode(codec, st, img) && opj_end_decompress(codec, st);
        opj_destroy_codec(codec); codec = nullptr;
        opj_stream_destroy(st); st = nullptr;
        if (ok) {
            ok = utils_opj_image_to_rgb(img, rgb_out, out_w, out_h);
            opj_image_destroy(img); img = nullptr;
            if (ok) return true;
        } else {
            opj_image_destroy(img); img = nullptr;
            if (try_r == 0) need_stream = (target_w > 0 && target_h > 0);
        }
    }

    // Step 2: Banded opj_set_decode_area() streaming box-average fallback for huge JP2s
    // with insufficient wavelet decomposition levels.
    if (need_stream && target_w > 0 && target_h > 0 && fw > 0 && fh > 0) {
        const double sc = std::min({1.0, static_cast<double>(target_w) / fw, static_cast<double>(target_h) / fh});
        const int dw = std::max(1, static_cast<int>(std::llround(fw * sc)));
        const int dh = std::max(1, static_cast<int>(std::llround(fh * sc)));
        std::vector<uint32_t> acc(static_cast<size_t>(dw) * dh * 4, 0);
        constexpr int BAND_H = 256;
        std::vector<uint8_t> band_rgb;
        for (int by = 0; by < fh; by += BAND_H) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const int bh = std::min(BAND_H, fh - by);
            opj_stream_t* bst = nullptr;
            opj_codec_t* bc = nullptr;
            opj_image_t* bi = nullptr;
            if (!open_hdr(bst, bc, bi)) return false;
            bool ok = opj_set_decode_area(bc, bi, x0, y0 + by, x1, y0 + by + bh) &&
                      opj_decode(bc, bst, bi) && opj_end_decompress(bc, bst);
            opj_destroy_codec(bc);
            opj_stream_destroy(bst);
            int bw = 0, bdh = 0;
            if (ok) ok = utils_opj_image_to_rgb(bi, band_rgb, bw, bdh) && bw == fw && bdh == bh;
            opj_image_destroy(bi);
            if (!ok) return false;
            for (int r = 0; r < bh; ++r) {
                const int ty = std::min(dh - 1, static_cast<int>((static_cast<uint64_t>(by + r) * dh) / fh));
                uint32_t* drow = acc.data() + static_cast<size_t>(ty) * dw * 4;
                const uint8_t* srow = band_rgb.data() + static_cast<size_t>(r) * fw * 3;
                for (int x = 0; x < fw; ++x) {
                    const int tx = std::min(dw - 1, static_cast<int>((static_cast<uint64_t>(x) * dw) / fw));
                    uint32_t* s = drow + static_cast<size_t>(tx) * 4;
                    s[0] += srow[static_cast<size_t>(x) * 3 + 0];
                    s[1] += srow[static_cast<size_t>(x) * 3 + 1];
                    s[2] += srow[static_cast<size_t>(x) * 3 + 2];
                    s[3] += 1;
                }
            }
        }
        rgb_out.resize(static_cast<size_t>(dw) * dh * 3);
        for (size_t i = 0; i < static_cast<size_t>(dw) * dh; ++i) {
            const uint32_t c = acc[i * 4 + 3];
            rgb_out[i * 3 + 0] = c ? static_cast<uint8_t>((acc[i * 4 + 0] + c / 2) / c) : 0;
            rgb_out[i * 3 + 1] = c ? static_cast<uint8_t>((acc[i * 4 + 1] + c / 2) / c) : 0;
            rgb_out[i * 3 + 2] = c ? static_cast<uint8_t>((acc[i * 4 + 2] + c / 2) / c) : 0;
        }
        out_w = dw;
        out_h = dh;
        return true;
    }
    return false;
}

static bool load_jp2_file(const std::string& path, int target_w, int target_h,
                          std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                          const std::atomic<bool>* cancelled) {
    uint8_t hdr[16]{};
    {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        if (f.gcount() < 4) return false;
    }
    OPJ_CODEC_FORMAT fmt = OPJ_CODEC_JP2;
    if (!detect_jp2_format(hdr, sizeof(hdr), fmt)) return false;
    return decode_jp2_impl([&]() {
        return opj_stream_create_default_file_stream(path.c_str(), OPJ_TRUE);
    }, fmt, target_w, target_h, rgb_out, out_w, out_h, cancelled);
}

static bool load_jp2_memory(const uint8_t* data, size_t size, int target_w, int target_h,
                            std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                            const std::atomic<bool>* cancelled) {
    OPJ_CODEC_FORMAT fmt = OPJ_CODEC_JP2;
    if (!detect_jp2_format(data, size, fmt)) return false;
    UtilsOpjMemStream mem{};
    return decode_jp2_impl([&]() -> opj_stream_t* {
        mem = UtilsOpjMemStream{data, size, 0};
        opj_stream_t* st = opj_stream_default_create(OPJ_TRUE);
        if (!st) return nullptr;
        opj_stream_set_user_data(st, &mem, nullptr);
        opj_stream_set_user_data_length(st, static_cast<OPJ_UINT64>(size));
        opj_stream_set_read_function(st, utils_opj_mem_read);
        opj_stream_set_skip_function(st, utils_opj_mem_skip);
        opj_stream_set_seek_function(st, utils_opj_mem_seek);
        return st;
    }, fmt, target_w, target_h, rgb_out, out_w, out_h, cancelled);
}
#endif

// Detect ISO BMFF ftyp brand for AVIF vs HEIF/HEIC containers.
enum class IsoBmffKind { NONE, AVIF, HEIF };
static IsoBmffKind detect_isobmff_image_kind(const uint8_t* data, size_t size) {
    if (!data || size < 12) return IsoBmffKind::NONE;
    if (std::memcmp(data + 4, "ftyp", 4) != 0) return IsoBmffKind::NONE;
    const uint32_t box_sz = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
                            (uint32_t(data[2]) << 8) | uint32_t(data[3]);
    const size_t limit = (box_sz >= 12) ? std::min<size_t>(size, box_sz) : std::min<size_t>(size, 64);
    bool saw_heif = false;
    auto check_brand = [&](const uint8_t* b) -> IsoBmffKind {
        if (std::memcmp(b, "avif", 4) == 0 || std::memcmp(b, "avis", 4) == 0) {
            return IsoBmffKind::AVIF;
        }
        if (std::memcmp(b, "heic", 4) == 0 || std::memcmp(b, "heix", 4) == 0 ||
            std::memcmp(b, "hevc", 4) == 0 || std::memcmp(b, "hevx", 4) == 0 ||
            std::memcmp(b, "mif1", 4) == 0 || std::memcmp(b, "msf1", 4) == 0 ||
            std::memcmp(b, "heim", 4) == 0 || std::memcmp(b, "heis", 4) == 0 ||
            std::memcmp(b, "hevm", 4) == 0 || std::memcmp(b, "hevs", 4) == 0) {
            saw_heif = true;
        }
        return IsoBmffKind::NONE;
    };
    if (check_brand(data + 8) == IsoBmffKind::AVIF) return IsoBmffKind::AVIF;
    for (size_t off = 16; off + 4 <= limit; off += 4) {
        if (check_brand(data + off) == IsoBmffKind::AVIF) return IsoBmffKind::AVIF;
    }
    return saw_heif ? IsoBmffKind::HEIF : IsoBmffKind::NONE;
}

static bool detect_jxl_signature(const uint8_t* data, size_t size) {
    if (!data) return false;
    if (size >= 2 && data[0] == 0xFF && data[1] == 0x0A) return true;
    static constexpr uint8_t JXL_BOX[12] = {0x00,0x00,0x00,0x0C,0x4A,0x58,0x4C,0x20,0x0D,0x0A,0x87,0x0A};
    return size >= 12 && std::memcmp(data, JXL_BOX, 12) == 0;
}

#ifdef PICEXPLORE_HAVE_AVIF
static void apply_avif_transforms(const avifImage* image, std::vector<uint8_t>& rgb, int& w, int& h) {
    if (!image || w <= 0 || h <= 0) return;
    // ISO/IEC 23008-12: irot is applied first (angle * 90 deg CCW), then imir (axis 0=vertical flip, 1=horizontal flip).
    if (image->transformFlags & AVIF_TRANSFORM_IROT) {
        const uint8_t angle = image->irot.angle & 3;
        if (angle == 1) orient_rgb(rgb, w, h, 8);      // 90 CCW == EXIF 8 (270 CW)
        else if (angle == 2) orient_rgb(rgb, w, h, 3); // 180
        else if (angle == 3) orient_rgb(rgb, w, h, 6); // 270 CCW == EXIF 6 (90 CW)
    }
    if (image->transformFlags & AVIF_TRANSFORM_IMIR) {
        if (image->imir.axis == 0) orient_rgb(rgb, w, h, 4);      // top-to-bottom flip
        else if (image->imir.axis == 1) orient_rgb(rgb, w, h, 2); // left-to-right flip
    }
}

static bool probe_avif_decoder(avifDecoder* dec, int& out_w, int& out_h) {
    if (!dec) return false;
    dec->maxThreads = 1;
    dec->strictFlags = AVIF_STRICT_DISABLED;
    if (avifDecoderParse(dec) != AVIF_RESULT_OK || !dec->image) return false;
    int w = static_cast<int>(dec->image->width);
    int h = static_cast<int>(dec->image->height);
    if ((dec->image->transformFlags & AVIF_TRANSFORM_IROT) && ((dec->image->irot.angle & 1) != 0)) {
        std::swap(w, h);
    }
    if (w <= 0 || h <= 0 || w > 1000000 || h > 1000000) return false;
    out_w = w;
    out_h = h;
    return true;
}

static bool decode_avif_decoder(avifDecoder* dec, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    if (!dec) return false;
    dec->maxThreads = 1;
    dec->strictFlags = AVIF_STRICT_DISABLED;
    if (avifDecoderParse(dec) != AVIF_RESULT_OK || !dec->image) return false;
    const uint64_t pixels = static_cast<uint64_t>(dec->image->width) * dec->image->height;
    if (pixels == 0 || pixels > 64000000ULL) return false;
    if (avifDecoderNextImage(dec) != AVIF_RESULT_OK) return false;

    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, dec->image);
    rgb.format = AVIF_RGB_FORMAT_RGB;
    rgb.depth = 8;
    const int w = static_cast<int>(dec->image->width);
    const int h = static_cast<int>(dec->image->height);
    rgb_out.resize(static_cast<size_t>(w) * h * 3);
    rgb.pixels = rgb_out.data();
    rgb.rowBytes = static_cast<uint32_t>(w * 3);
    if (avifImageYUVToRGB(dec->image, &rgb) != AVIF_RESULT_OK) {
        rgb_out.clear();
        return false;
    }
    int fw = w, fh = h;
    apply_avif_transforms(dec->image, rgb_out, fw, fh);
    out_w = fw;
    out_h = fh;
    return true;
}

static bool probe_avif_file(const std::string& path, int& out_w, int& out_h) {
    avifDecoder* dec = avifDecoderCreate();
    if (!dec) return false;
    bool ok = (avifDecoderSetIOFile(dec, path.c_str()) == AVIF_RESULT_OK) && probe_avif_decoder(dec, out_w, out_h);
    avifDecoderDestroy(dec);
    return ok;
}

static bool probe_avif_memory(const uint8_t* data, size_t size, int& out_w, int& out_h) {
    avifDecoder* dec = avifDecoderCreate();
    if (!dec) return false;
    bool ok = (avifDecoderSetIOMemory(dec, data, size) == AVIF_RESULT_OK) && probe_avif_decoder(dec, out_w, out_h);
    avifDecoderDestroy(dec);
    return ok;
}

static bool load_avif_file(const std::string& path, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    avifDecoder* dec = avifDecoderCreate();
    if (!dec) return false;
    bool ok = (avifDecoderSetIOFile(dec, path.c_str()) == AVIF_RESULT_OK) && decode_avif_decoder(dec, rgb_out, out_w, out_h);
    avifDecoderDestroy(dec);
    return ok;
}

static bool load_avif_memory(const uint8_t* data, size_t size, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    avifDecoder* dec = avifDecoderCreate();
    if (!dec) return false;
    bool ok = (avifDecoderSetIOMemory(dec, data, size) == AVIF_RESULT_OK) && decode_avif_decoder(dec, rgb_out, out_w, out_h);
    avifDecoderDestroy(dec);
    return ok;
}
#endif

#ifdef PICEXPLORE_HAVE_JXL
static bool probe_jxl_memory(const uint8_t* data, size_t size, int& out_w, int& out_h) {
    if (!data || size < 2) return false;
    JxlDecoder* dec = JxlDecoderCreate(nullptr);
    if (!dec) return false;
    bool ok = false;
    if (JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO) == JXL_DEC_SUCCESS) {
        JxlDecoderSetKeepOrientation(dec, JXL_FALSE);
        JxlDecoderSetInput(dec, data, size);
        JxlDecoderCloseInput(dec);
        if (JxlDecoderProcessInput(dec) == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info{};
            if (JxlDecoderGetBasicInfo(dec, &info) == JXL_DEC_SUCCESS &&
                info.xsize > 0 && info.ysize > 0 && info.xsize <= 1000000 && info.ysize <= 1000000) {
                out_w = static_cast<int>(info.xsize);
                out_h = static_cast<int>(info.ysize);
                ok = true;
            }
        }
    }
    JxlDecoderDestroy(dec);
    return ok;
}

static bool load_jxl_memory(const uint8_t* data, size_t size,
                            std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    if (!data || size < 2) return false;
    JxlDecoder* dec = JxlDecoderCreate(nullptr);
    if (!dec) return false;
    bool ok = false;
    if (JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) == JXL_DEC_SUCCESS) {
        JxlDecoderSetKeepOrientation(dec, JXL_FALSE);
        JxlDecoderSetInput(dec, data, size);
        JxlDecoderCloseInput(dec);
        JxlBasicInfo info{};
        const JxlPixelFormat fmt{3, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
        while (true) {
            const JxlDecoderStatus status = JxlDecoderProcessInput(dec);
            if (status == JXL_DEC_BASIC_INFO) {
                if (JxlDecoderGetBasicInfo(dec, &info) != JXL_DEC_SUCCESS) break;
                if (info.xsize == 0 || info.ysize == 0 ||
                    static_cast<uint64_t>(info.xsize) * info.ysize > 64000000ULL) {
                    break;
                }
            } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
                size_t buf_sz = 0;
                if (JxlDecoderImageOutBufferSize(dec, &fmt, &buf_sz) != JXL_DEC_SUCCESS) break;
                const size_t expected = static_cast<size_t>(info.xsize) * info.ysize * 3;
                if (buf_sz != expected) break;
                rgb_out.resize(buf_sz);
                if (JxlDecoderSetImageOutBuffer(dec, &fmt, rgb_out.data(), rgb_out.size()) != JXL_DEC_SUCCESS) break;
            } else if (status == JXL_DEC_FULL_IMAGE) {
                out_w = static_cast<int>(info.xsize);
                out_h = static_cast<int>(info.ysize);
                ok = true;
                break;
            } else if (status == JXL_DEC_SUCCESS) {
                break;
            } else {
                break;
            }
        }
    }
    JxlDecoderDestroy(dec);
    if (!ok) rgb_out.clear();
    return ok;
}

static bool load_jxl_file(const std::string& path, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const std::streampos end_pos = f.tellg();
    if (end_pos <= 2 || static_cast<uint64_t>(end_pos) > 128ULL * 1024 * 1024) return false;
    std::vector<uint8_t> data(static_cast<size_t>(end_pos));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return false;
    return load_jxl_memory(data.data(), data.size(), rgb_out, out_w, out_h);
}
#endif

#ifdef PICEXPLORE_HAVE_HEIF
static bool probe_heif_context(heif_context* ctx, int& out_w, int& out_h) {
    if (!ctx) return false;
    heif_image_handle* handle = nullptr;
    const heif_error err = heif_context_get_primary_image_handle(ctx, &handle);
    if (err.code != heif_error_Ok || !handle) return false;
    const int w = heif_image_handle_get_width(handle);
    const int h = heif_image_handle_get_height(handle);
    heif_image_handle_release(handle);
    if (w <= 0 || h <= 0 || w > 1000000 || h > 1000000) return false;
    out_w = w;
    out_h = h;
    return true;
}

static bool decode_heif_context(heif_context* ctx, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    if (!ctx) return false;
    heif_image_handle* handle = nullptr;
    if (heif_context_get_primary_image_handle(ctx, &handle).code != heif_error_Ok || !handle) return false;
    const int w = heif_image_handle_get_width(handle);
    const int h = heif_image_handle_get_height(handle);
    if (w <= 0 || h <= 0 || static_cast<uint64_t>(w) * h > 64000000ULL) {
        heif_image_handle_release(handle);
        return false;
    }
    heif_image* img = nullptr;
    const heif_error derr = heif_decode_image(handle, &img, heif_colorspace_RGB, heif_chroma_interleaved_RGB, nullptr);
    heif_image_handle_release(handle);
    if (derr.code != heif_error_Ok || !img) return false;

    const int iw = heif_image_get_width(img, heif_channel_interleaved);
    const int ih = heif_image_get_height(img, heif_channel_interleaved);
    size_t stride = 0;
    const uint8_t* plane = heif_image_get_plane_readonly2(img, heif_channel_interleaved, &stride);
    bool ok = false;
    if (plane && iw > 0 && ih > 0 && stride >= static_cast<size_t>(iw) * 3) {
        rgb_out.resize(static_cast<size_t>(iw) * ih * 3);
        for (int y = 0; y < ih; ++y) {
            std::memcpy(rgb_out.data() + static_cast<size_t>(y) * iw * 3,
                        plane + static_cast<size_t>(y) * stride,
                        static_cast<size_t>(iw) * 3);
        }
        out_w = iw;
        out_h = ih;
        ok = true;
    }
    heif_image_release(img);
    return ok;
}

static bool probe_heif_file(const std::string& path, int& out_w, int& out_h) {
    heif_context* ctx = heif_context_alloc();
    if (!ctx) return false;
    bool ok = (heif_context_read_from_file(ctx, path.c_str(), nullptr).code == heif_error_Ok) &&
              probe_heif_context(ctx, out_w, out_h);
    heif_context_free(ctx);
    return ok;
}

static bool probe_heif_memory(const uint8_t* data, size_t size, int& out_w, int& out_h) {
    heif_context* ctx = heif_context_alloc();
    if (!ctx) return false;
    bool ok = (heif_context_read_from_memory_without_copy(ctx, data, size, nullptr).code == heif_error_Ok) &&
              probe_heif_context(ctx, out_w, out_h);
    heif_context_free(ctx);
    return ok;
}

static bool load_heif_file(const std::string& path, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    heif_context* ctx = heif_context_alloc();
    if (!ctx) return false;
    bool ok = (heif_context_read_from_file(ctx, path.c_str(), nullptr).code == heif_error_Ok) &&
              decode_heif_context(ctx, rgb_out, out_w, out_h);
    heif_context_free(ctx);
    return ok;
}

static bool load_heif_memory(const uint8_t* data, size_t size, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h) {
    heif_context* ctx = heif_context_alloc();
    if (!ctx) return false;
    bool ok = (heif_context_read_from_memory_without_copy(ctx, data, size, nullptr).code == heif_error_Ok) &&
              decode_heif_context(ctx, rgb_out, out_w, out_h);
    heif_context_free(ctx);
    return ok;
}
#endif

} // namespace

ImageProbe probe_image_memory(const uint8_t* data, size_t size, const std::string& ext_hint) {
    (void)ext_hint;
    ImageProbe result;
    if (!data || size < 8) {
        result.error = "Empty image buffer";
        return result;
    }
    result.encoded_size = size;
    int channels = 0;

    if (size >= 8 && !png_sig_cmp(data, 0, 8)) {
        result.format = ImageFormat::PNG;
        result.supports_tiles = size >= 29 && data[28] == PNG_INTERLACE_NONE;
    } else if (size >= 2 && data[0] == 0xff && data[1] == 0xd8) {
        result.format = ImageFormat::JPEG;
        result.supports_tiles = true;
        TinyEXIF::EXIFInfo exif(data, static_cast<unsigned>(std::min<size_t>(size, 256 * 1024)));
        if (exif.Orientation >= 1 && exif.Orientation <= 8) result.orientation = exif.Orientation;
    } else if (size >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4)) {
        result.format = ImageFormat::WEBP;
        WebPBitstreamFeatures feat{};
        if (WebPGetFeatures(data, size, &feat) == VP8_STATUS_OK) {
            result.width = feat.width;
            result.height = feat.height;
            result.supports_tiles = !feat.has_animation;
        }
    } else if (size >= 4 && ((!memcmp(data, "II", 2) && (data[2] == 42 || data[2] == 43)) ||
                             (!memcmp(data, "MM", 2) && (data[3] == 42 || data[3] == 43)))) {
        result.format = ImageFormat::TIFF;
        TiffMemReadBuf buf{data, size, 0};
        TIFFSetWarningHandler(nullptr);
        TIFFSetErrorHandler(nullptr);
        TIFF* tif = TIFFClientOpen("mem_tif", "rm", &buf, tiff_mem_read, tiff_mem_write,
                                   tiff_mem_seek, tiff_mem_close, tiff_mem_size, nullptr, nullptr);
        if (tif) {
            uint32_t w = 0, h = 0;
            uint16_t planar = PLANARCONFIG_CONTIG;
            TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w);
            TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h);
            TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar);
            TIFFClose(tif);
            if (w <= INT_MAX && h <= INT_MAX) {
                result.width = static_cast<int>(w);
                result.height = static_cast<int>(h);
                result.supports_tiles = (planar == PLANARCONFIG_CONTIG);
            }
        }
#ifdef PICEXPLORE_HAVE_OPENJPEG
    } else if (OPJ_CODEC_FORMAT jp2_fmt; detect_jp2_format(data, size, jp2_fmt)) {
        result.format = ImageFormat::JP2;
        UtilsOpjMemStream mem{data, size, 0};
        if (opj_stream_t* st = opj_stream_default_create(OPJ_TRUE)) {
            opj_stream_set_user_data(st, &mem, nullptr);
            opj_stream_set_user_data_length(st, static_cast<OPJ_UINT64>(size));
            opj_stream_set_read_function(st, utils_opj_mem_read);
            opj_stream_set_skip_function(st, utils_opj_mem_skip);
            opj_stream_set_seek_function(st, utils_opj_mem_seek);
            if (probe_jp2_stream(st, jp2_fmt, result.width, result.height)) {
                result.supports_tiles = true;
            }
            opj_stream_destroy(st);
        }
#endif
#ifdef PICEXPLORE_HAVE_JXL
    } else if (detect_jxl_signature(data, size)) {
        result.format = ImageFormat::JXL;
        probe_jxl_memory(data, size, result.width, result.height);
#endif
    } else if (IsoBmffKind iso = detect_isobmff_image_kind(data, size); iso != IsoBmffKind::NONE) {
        if (iso == IsoBmffKind::AVIF) {
#ifdef PICEXPLORE_HAVE_AVIF
            result.format = ImageFormat::AVIF;
            probe_avif_memory(data, size, result.width, result.height);
#elif defined(PICEXPLORE_HAVE_HEIF)
            result.format = ImageFormat::HEIF;
            probe_heif_memory(data, size, result.width, result.height);
#endif
        } else {
#ifdef PICEXPLORE_HAVE_HEIF
            result.format = ImageFormat::HEIF;
            probe_heif_memory(data, size, result.width, result.height);
#endif
        }
    } else if (size >= 16 && std::memcmp(data, "AT&TFORM", 8) == 0 &&
               (std::memcmp(data + 12, "DJVU", 4) == 0 || std::memcmp(data + 12, "DJVM", 4) == 0 ||
                std::memcmp(data + 12, "PM44", 4) == 0 || std::memcmp(data + 12, "BM44", 4) == 0)) {
        result.format = ImageFormat::DJVU;
        djvu::DjvuDocument doc;
        if (doc.open_memory(std::vector<uint8_t>(data, data + size)) && doc.page_count() > 0) {
            const auto& p0 = doc.page_desc(0);
            result.width = static_cast<int>(p0.info.display_width());
            result.height = static_cast<int>(p0.info.display_height());
        }
    } else {
        result.format = ImageFormat::OTHER;
        UncompressedBmpInfo binfo;
        if (parse_uncompressed_bmp_header(data, size, binfo)) {
            result.width = binfo.width;
            result.height = binfo.height;
            result.supports_tiles = true;
        }
    }

    if (result.format != ImageFormat::WEBP && result.format != ImageFormat::TIFF &&
        result.format != ImageFormat::JP2 && result.format != ImageFormat::AVIF &&
        result.format != ImageFormat::JXL && result.format != ImageFormat::HEIF &&
        result.format != ImageFormat::DJVU) {
        if (size <= static_cast<size_t>(INT_MAX)) {
            stbi_info_from_memory(data, static_cast<int>(size), &result.width, &result.height, &channels);
        }
    }
    if (result.orientation >= 5) std::swap(result.width, result.height);
    if (result.width <= 0 || result.height <= 0 || result.width > 1000000 || result.height > 1000000) {
        result.width = result.height = 0;
        result.supports_tiles = false;
        result.error = "Cannot identify image header in memory";
    }
    return result;
}

DecodeResult decode_image_memory(const uint8_t* data, size_t size, const std::string& ext_hint,
                                 int max_w, int max_h, const std::atomic<bool>* cancelled) {
    DecodeResult result;
    auto stopped = [&] { return cancelled && cancelled->load(); };
    if (stopped()) { result.status = DecodeStatus::CANCELLED; return result; }
    result.source = probe_image_memory(data, size, ext_hint);
    if (!result.source) { result.error = result.source.error; return result; }
    const auto& source = result.source;
    const uint64_t pixels = uint64_t(source.width) * source.height;
    const bool scaled = max_w > 0 && max_h > 0;
    if ((!scaled && pixels > 64000000ULL) ||
        (!scaled && source.format == ImageFormat::TIFF && pixels > 16000000ULL) ||
        ((source.format == ImageFormat::AVIF || source.format == ImageFormat::JXL ||
          source.format == ImageFormat::HEIF) && pixels > 64000000ULL) ||
        (source.format == ImageFormat::OTHER && (!scaled || !source.supports_tiles) && pixels > 32000000ULL)) {
        result.status = DecodeStatus::TOO_LARGE;
        result.error = "This embedded image exceeds the decoder memory limit; a smaller copy is required.";
        return result;
    }
    uint64_t estimate = pixels * 6 + size + 1024 * 1024;
    if (source.format == ImageFormat::JPEG && scaled) {
        unsigned scale = 1;
        while (scale < 8 && source.width / (scale * 2) >= unsigned(max_w) &&
               source.height / (scale * 2) >= unsigned(max_h)) scale *= 2;
        estimate = pixels / (scale * scale) * 6 + size + 1024 * 1024;
    } else if ((source.format == ImageFormat::PNG || source.format == ImageFormat::TIFF ||
                source.format == ImageFormat::WEBP || source.format == ImageFormat::JP2 ||
                source.format == ImageFormat::OTHER) &&
               source.supports_tiles && scaled) {
        const double sc = std::min({1.0, double(max_w) / source.width, double(max_h) / source.height});
        estimate = uint64_t(std::max(1, int(source.width * sc))) *
                   uint64_t(std::max(1, int(source.height * sc))) * 20 + size + 4 * 1024 * 1024;
    }
    WorkPermit work(cancelled);
    if (!work) { result.status = DecodeStatus::CANCELLED; return result; }
    auto memory = ByteBudget::decode().acquire(estimate, cancelled);
    if (!memory) {
        result.status = stopped() ? DecodeStatus::CANCELLED : DecodeStatus::TOO_LARGE;
        result.error = "Image decoding exceeds the shared memory budget.";
        return result;
    }

    bool ok = false;
    int tw = max_w, th = max_h;
    if (source.orientation >= 5) std::swap(tw, th);
    switch (source.format) {
        case ImageFormat::JPEG: ok = load_jpeg_memory_scaled(data, size, tw, th, result.rgb, result.width, result.height); break;
        case ImageFormat::PNG:  ok = load_png_memory(data, size, tw, th, result.rgb, result.width, result.height, cancelled); break;
        case ImageFormat::WEBP: ok = load_webp_memory(data, size, tw, th, result.rgb, result.width, result.height); break;
        case ImageFormat::TIFF: ok = load_tiff_memory(data, size, tw, th, result.rgb, result.width, result.height, cancelled); break;
#ifdef PICEXPLORE_HAVE_OPENJPEG
        case ImageFormat::JP2:  ok = load_jp2_memory(data, size, tw, th, result.rgb, result.width, result.height, cancelled); break;
#endif
#ifdef PICEXPLORE_HAVE_AVIF
        case ImageFormat::AVIF: ok = load_avif_memory(data, size, result.rgb, result.width, result.height); break;
#endif
#ifdef PICEXPLORE_HAVE_JXL
        case ImageFormat::JXL:  ok = load_jxl_memory(data, size, result.rgb, result.width, result.height); break;
#endif
#ifdef PICEXPLORE_HAVE_HEIF
        case ImageFormat::HEIF: ok = load_heif_memory(data, size, result.rgb, result.width, result.height); break;
#endif
        case ImageFormat::DJVU: {
            djvu::DjvuDocument doc;
            djvu::RgbImage dimg;
            auto ext_dec = [](const uint8_t* edata, size_t esize, bool is_jp2, djvu::RgbImage& eout) -> bool {
                if (!is_jp2) {
                    std::vector<uint8_t> rgb;
                    int w = 0, h = 0;
                    if (!decode_jpeg_memory(edata, esize, rgb, w, h, false) || w <= 0 || h <= 0) return false;
                    eout.width = static_cast<uint32_t>(w);
                    eout.height = static_cast<uint32_t>(h);
                    eout.rgb = std::move(rgb);
                    return true;
                }
                DecodeResult dr = decode_image_memory(edata, esize, "jp2", 0, 0, nullptr);
                if (!dr || dr.width <= 0 || dr.height <= 0) return false;
                eout.width = static_cast<uint32_t>(dr.width);
                eout.height = static_cast<uint32_t>(dr.height);
                eout.rgb = std::move(dr.rgb);
                return true;
            };
            if (doc.open_memory(std::vector<uint8_t>(data, data + size)) &&
                doc.render_page(0, dimg, tw > 0 ? static_cast<uint32_t>(tw) : 0u,
                                th > 0 ? static_cast<uint32_t>(th) : 0u, ext_dec, cancelled)) {
                result.width = static_cast<int>(dimg.width);
                result.height = static_cast<int>(dimg.height);
                result.rgb = std::move(dimg.rgb);
                ok = true;
            }
            break;
        }
        default: {
            if (scaled && source.supports_tiles &&
                load_bmp_scaled_streaming_memory(data, size, tw, th, result.rgb, result.width, result.height, cancelled)) {
                ok = true;
            } else if (pixels <= 32000000ULL && size <= static_cast<size_t>(INT_MAX)) {
                int ch = 0;
                auto* pix = stbi_load_from_memory(data, static_cast<int>(size), &result.width, &result.height, &ch, 3);
                if (pix) {
                    result.rgb.assign(pix, pix + size_t(result.width) * result.height * 3);
                    stbi_image_free(pix);
                    ok = true;
                }
            }
            break;
        }
    }
    if (ok) {
        orient_rgb(result.rgb, result.width, result.height, source.orientation);
        if (scaled && (result.width > max_w || result.height > max_h)) {
            const double sc = std::min(double(max_w) / result.width, double(max_h) / result.height);
            const int rw = std::max(1, int(result.width * sc));
            const int rh = std::max(1, int(result.height * sc));
            std::vector<uint8_t> resized(size_t(rw) * rh * 3);
            ok = stbir_resize_uint8_linear(result.rgb.data(), result.width, result.height, 0,
                                           resized.data(), rw, rh, 0, STBIR_RGB) != nullptr;
            result.rgb = std::move(resized);
            result.width = rw;
            result.height = rh;
        }
    }
    if (stopped()) result.status = DecodeStatus::CANCELLED;
    else if (ok && result.width > 0 && result.height > 0 &&
             result.rgb.size() == size_t(result.width) * result.height * 3) {
        result.status = DecodeStatus::READY;
    } else {
        result.rgb.clear();
        result.error = "Cannot decode embedded image";
    }
    return result;
}

ImageProbe probe_image(const std::string& path) {
    ImageProbe result;
    const auto vp = parse_virtual_image_path(path);
    if (vp.is_virtual) {
        if (vp.kind == ContainerKind::Pdf) {
            PdfImageDescriptor desc;
            if (default_pdf_image_provider().probe_image(vp.container_path, vp.obj_num, desc) &&
                desc.width > 0 && desc.height > 0 && desc.width <= 1000000 && desc.height <= 1000000) {
                result.format = (desc.ext == "jpg") ? ImageFormat::JPEG : ImageFormat::OTHER;
                result.width = desc.width;
                result.height = desc.height;
                result.orientation = 1;
                result.encoded_size = desc.encoded_size;
                result.supports_tiles = PdfImageProvider::supports_streaming(desc);
            } else {
                result.error = "Cannot identify embedded PDF image: " + path;
            }
            return result;
        }
        if (vp.kind == ContainerKind::Djvu) {
            DjvuPageDescriptor desc;
            if (default_djvu_image_provider().probe_page(vp.container_path, vp.page, desc) &&
                desc.width > 0 && desc.height > 0 && desc.width <= 1000000 && desc.height <= 1000000) {
                result.format = ImageFormat::DJVU;
                result.width = desc.width;
                result.height = desc.height;
                result.orientation = 1;
                result.encoded_size = desc.encoded_size;
            } else {
                result.error = "Cannot identify DjVu page: " + path;
            }
            return result;
        }
        std::vector<uint8_t> bytes;
        if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes) || bytes.empty()) {
            result.error = "Cannot extract embedded image: " + path;
            return result;
        }
        result = probe_image_memory(bytes.data(), bytes.size(), vp.ext);
        if (!result) result.error = "Cannot identify embedded image: " + path;
        return result;
    }

    // Single-open 64 KB read: probes PNG, BMP, WebP, and >99% of JPEGs (including EXIF)
    // without opening the file a second time in stbi_info().
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        result.error = "Cannot open image: " + path;
        return result;
    }
    std::vector<uint8_t> buf(65536);
    file.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    const size_t size = static_cast<size_t>(std::max<std::streamsize>(0, file.gcount()));
    const uint8_t* header = buf.data();
    int channels = 0;

    if (size >= 24 && !png_sig_cmp(header, 0, 8)) {
        result.format = ImageFormat::PNG;
        result.supports_tiles = size >= 29 && header[28] == PNG_INTERLACE_NONE;
        if (memcmp(header + 12, "IHDR", 4) == 0) {
            const uint32_t pw = (uint32_t(header[16]) << 24) | (uint32_t(header[17]) << 16) |
                                (uint32_t(header[18]) << 8) | uint32_t(header[19]);
            const uint32_t ph = (uint32_t(header[20]) << 24) | (uint32_t(header[21]) << 16) |
                                (uint32_t(header[22]) << 8) | uint32_t(header[23]);
            if (pw <= INT_MAX && ph <= INT_MAX) {
                result.width = static_cast<int>(pw);
                result.height = static_cast<int>(ph);
            }
        }
    } else if (size >= 2 && header[0] == 0xff && header[1] == 0xd8) {
        result.format = ImageFormat::JPEG;
        result.supports_tiles = true;
        TinyEXIF::EXIFInfo exif(header, static_cast<unsigned>(size));
        if (exif.Orientation >= 1 && exif.Orientation <= 8) result.orientation = exif.Orientation;
        parse_jpeg_sof_dimensions(header, size, result.width, result.height);
    } else if (size >= 12 && !memcmp(header, "RIFF", 4) && !memcmp(header + 8, "WEBP", 4)) {
        result.format = ImageFormat::WEBP;
        WebPBitstreamFeatures feat{};
        if (WebPGetFeatures(header, size, &feat) == VP8_STATUS_OK) {
            result.width = feat.width;
            result.height = feat.height;
            result.supports_tiles = !feat.has_animation;
        }
    } else if (size >= 4 && ((!memcmp(header, "II", 2) && (header[2] == 42 || header[2] == 43)) ||
                             (!memcmp(header, "MM", 2) && (header[3] == 42 || header[3] == 43)))) {
        result.format = ImageFormat::TIFF;
        silence_libtiff_once();
        TIFF* tif = TIFFOpen(path.c_str(), "r");
        if (tif) {
            uint32_t w = 0, h = 0;
            uint16_t planar = PLANARCONFIG_CONTIG;
            TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w);
            TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h);
            TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar);
            TIFFClose(tif);
            if (w <= INT_MAX && h <= INT_MAX) {
                result.width = w;
                result.height = h;
                result.supports_tiles = (planar == PLANARCONFIG_CONTIG);
            }
        }
    } else if (size >= 26 && header[0] == 'B' && header[1] == 'M') {
        result.format = ImageFormat::OTHER;
        UncompressedBmpInfo binfo;
        if (parse_uncompressed_bmp_header(header, size, binfo)) {
            result.width = binfo.width;
            result.height = binfo.height;
            result.supports_tiles = true;
        } else {
            const uint32_t dib_sz = uint32_t(header[14]) | (uint32_t(header[15]) << 8) |
                                    (uint32_t(header[16]) << 16) | (uint32_t(header[17]) << 24);
            if (dib_sz >= 40) {
                const int32_t bw = static_cast<int32_t>(uint32_t(header[18]) | (uint32_t(header[19]) << 8) |
                                                        (uint32_t(header[20]) << 16) | (uint32_t(header[21]) << 24));
                const int32_t bh = static_cast<int32_t>(uint32_t(header[22]) | (uint32_t(header[23]) << 8) |
                                                        (uint32_t(header[24]) << 16) | (uint32_t(header[25]) << 24));
                if (bw > 0 && bh != 0 && bh != INT32_MIN) {
                    result.width = bw;
                    result.height = std::abs(bh);
                }
            }
        }
#ifdef PICEXPLORE_HAVE_OPENJPEG
    } else if (OPJ_CODEC_FORMAT jp2_fmt; detect_jp2_format(header, size, jp2_fmt)) {
        result.format = ImageFormat::JP2;
        if (opj_stream_t* st = opj_stream_create_default_file_stream(path.c_str(), OPJ_TRUE)) {
            if (probe_jp2_stream(st, jp2_fmt, result.width, result.height)) {
                result.supports_tiles = true;
            }
            opj_stream_destroy(st);
        }
#endif
#ifdef PICEXPLORE_HAVE_JXL
    } else if (detect_jxl_signature(header, size)) {
        result.format = ImageFormat::JXL;
        probe_jxl_memory(header, size, result.width, result.height);
#endif
    } else if (IsoBmffKind iso = detect_isobmff_image_kind(header, size); iso != IsoBmffKind::NONE) {
        if (iso == IsoBmffKind::AVIF) {
#ifdef PICEXPLORE_HAVE_AVIF
            result.format = ImageFormat::AVIF;
            probe_avif_file(path, result.width, result.height);
#elif defined(PICEXPLORE_HAVE_HEIF)
            result.format = ImageFormat::HEIF;
            probe_heif_file(path, result.width, result.height);
#endif
        } else {
#ifdef PICEXPLORE_HAVE_HEIF
            result.format = ImageFormat::HEIF;
            probe_heif_file(path, result.width, result.height);
#endif
        }
    } else if (size >= 16 && std::memcmp(header, "AT&TFORM", 8) == 0 &&
               (std::memcmp(header + 12, "DJVU", 4) == 0 || std::memcmp(header + 12, "DJVM", 4) == 0 ||
                std::memcmp(header + 12, "PM44", 4) == 0 || std::memcmp(header + 12, "BM44", 4) == 0)) {
        result.format = ImageFormat::DJVU;
        DjvuPageDescriptor desc;
        if (default_djvu_image_provider().probe_page(path, 1, desc)) {
            result.width = desc.width;
            result.height = desc.height;
            result.encoded_size = desc.encoded_size;
        }
    } else if (size >= 10 && (std::memcmp(header, "GIF87a", 6) == 0 || std::memcmp(header, "GIF89a", 6) == 0)) {
        result.format = ImageFormat::OTHER;
        result.width = static_cast<int>(uint16_t(header[6]) | (uint16_t(header[7]) << 8));
        result.height = static_cast<int>(uint16_t(header[8]) | (uint16_t(header[9]) << 8));
    } else if (size >= 22 && std::memcmp(header, "8BPS", 4) == 0) {
        result.format = ImageFormat::OTHER;
        result.height = static_cast<int>((uint32_t(header[14]) << 24) | (uint32_t(header[15]) << 16) |
                                         (uint32_t(header[16]) << 8) | uint32_t(header[17]));
        result.width = static_cast<int>((uint32_t(header[18]) << 24) | (uint32_t(header[19]) << 16) |
                                        (uint32_t(header[20]) << 8) | uint32_t(header[21]));
    } else {
        result.format = ImageFormat::OTHER;
    }

    // Fallback to stbi_info only when dimensions weren't found in the initial 64 KB buffer
    if ((result.width <= 0 || result.height <= 0) &&
        result.format != ImageFormat::WEBP && result.format != ImageFormat::TIFF &&
        result.format != ImageFormat::JP2 && result.format != ImageFormat::AVIF &&
        result.format != ImageFormat::JXL && result.format != ImageFormat::HEIF &&
        result.format != ImageFormat::DJVU) {
        stbi_info(path.c_str(), &result.width, &result.height, &channels);
    }
    if (result.orientation >= 5) std::swap(result.width, result.height);
    if (result.width <= 0 || result.height <= 0 || result.width > 1000000 || result.height > 1000000) {
        result.width = result.height = 0;
        result.supports_tiles = false;
        result.error = "Cannot identify the image header: " + path;
    }
    return result;
}

void orient_rgb(std::vector<uint8_t>& rgb, int& width, int& height, int orientation) {
    if (orientation <= 1 || orientation > 8 || width <= 0 || height <= 0) return;
    const int nw = orientation >= 5 ? height : width, nh = orientation >= 5 ? width : height;
    std::vector<uint8_t> output(rgb.size());
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        int dx = x, dy = y;
        switch (orientation) {
        case 2: dx = width - 1 - x; break;
        case 3: dx = width - 1 - x; dy = height - 1 - y; break;
        case 4: dy = height - 1 - y; break;
        case 5: dx = y; dy = x; break;
        case 6: dx = height - 1 - y; dy = x; break;
        case 7: dx = height - 1 - y; dy = width - 1 - x; break;
        case 8: dx = y; dy = width - 1 - x; break;
        }
        std::copy_n(rgb.data() + (size_t(y) * width + x) * 3, 3,
                    output.data() + (size_t(dy) * nw + dx) * 3);
    }
    rgb = std::move(output); width = nw; height = nh;
}

DecodeResult decode_image(const std::string& path, int max_w, int max_h, const std::atomic<bool>* cancelled) {
    DecodeResult result;
    auto stopped = [&] { return cancelled && cancelled->load(); };
    if (stopped()) { result.status = DecodeStatus::CANCELLED; return result; }
    FileStamp before, after;
    if (!read_file_stamp(path, before)) { result.error = "Cannot read " + path; return result; }
    result.source = probe_image(path);
    if (!result.source) { result.error = result.source.error; return result; }
    const auto& source = result.source;
    const auto vp = parse_virtual_image_path(path);
    if (vp.is_virtual) {
        if (vp.kind == ContainerKind::Djvu) {
            const uint64_t pixels = uint64_t(source.width) * source.height;
            const bool scaled = max_w > 0 && max_h > 0;
            if (!scaled && pixels > 64000000ULL) {
                result.status = DecodeStatus::TOO_LARGE;
                result.error = "This DjVu page exceeds the decoder memory limit; a smaller copy is required.";
                return result;
            }
            const double sc = scaled ? std::min({1.0, double(max_w) / source.width, double(max_h) / source.height}) : 1.0;
            const uint64_t out_px = uint64_t(std::max(1, int(source.width * sc))) *
                                    uint64_t(std::max(1, int(source.height * sc)));
            const uint64_t estimate = out_px * 6 + pixels / 4 + 4 * 1024 * 1024;
            WorkPermit work(cancelled);
            if (!work) { result.status = DecodeStatus::CANCELLED; return result; }
            auto memory = ByteBudget::decode().acquire(estimate, cancelled);
            if (!memory) {
                result.status = stopped() ? DecodeStatus::CANCELLED : DecodeStatus::TOO_LARGE;
                result.error = "Image decoding exceeds the shared memory budget.";
                return result;
            }
            bool ok = default_djvu_image_provider().decode_page(
                vp.container_path, vp.page, max_w, max_h, result.rgb, result.width, result.height, cancelled);
            if (stopped()) result.status = DecodeStatus::CANCELLED;
            else if (!read_file_stamp(path, after) || before != after) result.status = DecodeStatus::SOURCE_CHANGED;
            else if (ok && result.width > 0 && result.height > 0 &&
                     result.rgb.size() == size_t(result.width) * result.height * 3)
                result.status = DecodeStatus::READY;
            if (!result) {
                result.rgb.clear();
                result.error = result.status == DecodeStatus::SOURCE_CHANGED
                    ? "DjVu file changed while page was being decoded; retry."
                    : "Cannot decode DjVu page " + path;
            }
            return result;
        }
        if (vp.kind != ContainerKind::Pdf) {
            std::vector<uint8_t> bytes;
            if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes, cancelled) ||
                bytes.empty()) {
                result.status = stopped() ? DecodeStatus::CANCELLED : DecodeStatus::FAILED;
                result.error = "Cannot extract embedded image " + path;
                return result;
            }
            DecodeResult mem_res = decode_image_memory(bytes.data(), bytes.size(), vp.ext, max_w, max_h, cancelled);
            if (!stopped() && (!read_file_stamp(path, after) || before != after)) {
                mem_res.status = DecodeStatus::SOURCE_CHANGED;
                mem_res.rgb.clear();
                mem_res.error = "Container changed while image was being decoded; retry.";
            }
            return mem_res;
        }
        const uint64_t pixels = uint64_t(source.width) * source.height;
        const bool scaled = max_w > 0 && max_h > 0;
        const bool stream_scaled = scaled && source.supports_tiles;
        if ((!scaled && pixels > 64000000) ||
            (source.format != ImageFormat::JPEG && !stream_scaled && pixels > 32000000)) {
            result.status = DecodeStatus::TOO_LARGE;
            result.error = "This embedded PDF image exceeds the decoder memory limit; a smaller copy is required.";
            return result;
        }
        uint64_t estimate = pixels * 6 + 1024 * 1024;
        if (source.format == ImageFormat::JPEG && scaled) {
            unsigned scale = 1;
            while (scale < 8 && source.width / (scale * 2) >= unsigned(max_w) &&
                   source.height / (scale * 2) >= unsigned(max_h)) scale *= 2;
            estimate = pixels / (scale * scale) * 6 + 1024 * 1024;
        } else if (stream_scaled) {
            const double sc = std::min({1.0, double(max_w) / source.width, double(max_h) / source.height});
            const uint64_t out_px = uint64_t(std::max(1, int(source.width * sc))) *
                                    uint64_t(std::max(1, int(source.height * sc)));
            estimate = out_px * 6 + uint64_t(source.width) * 48 + source.encoded_size + 2 * 1024 * 1024;
        }
        WorkPermit work(cancelled);
        if (!work) { result.status = DecodeStatus::CANCELLED; return result; }
        auto memory = ByteBudget::decode().acquire(estimate, cancelled);
        if (!memory) {
            result.status = stopped() ? DecodeStatus::CANCELLED : DecodeStatus::TOO_LARGE;
            result.error = "Image decoding exceeds the shared memory budget.";
            return result;
        }
        try {
            PdfDecodedImage pdf_dec = default_pdf_image_provider().decode_image(
                vp.container_path, vp.obj_num, max_w, max_h, cancelled);
            bool ok = static_cast<bool>(pdf_dec);
            if (ok) {
                result.rgb = std::move(pdf_dec.rgb);
                result.width = pdf_dec.width;
                result.height = pdf_dec.height;
                if (scaled && (result.width > max_w || result.height > max_h)) {
                    const double scale = std::min(double(max_w) / result.width, double(max_h) / result.height);
                    const int w = std::max(1, int(result.width * scale));
                    const int h = std::max(1, int(result.height * scale));
                    std::vector<uint8_t> resized(size_t(w) * h * 3);
                    ok = stbir_resize_uint8_linear(result.rgb.data(), result.width, result.height, 0,
                                                   resized.data(), w, h, 0, STBIR_RGB) != nullptr;
                    result.rgb = std::move(resized);
                    result.width = w;
                    result.height = h;
                }
            }
            if (stopped()) result.status = DecodeStatus::CANCELLED;
            else if (!read_file_stamp(path, after) || before != after) result.status = DecodeStatus::SOURCE_CHANGED;
            else if (ok && result.width > 0 && result.height > 0 &&
                     result.rgb.size() == size_t(result.width) * result.height * 3)
                result.status = DecodeStatus::READY;
            if (!result) {
                result.rgb.clear();
                result.error = result.status == DecodeStatus::SOURCE_CHANGED
                    ? "PDF changed while image was being decoded; retry."
                    : "Cannot decode embedded PDF image " + path;
            }
        } catch (const std::exception& e) { result.rgb.clear(); result.error = e.what(); }
        return result;
    }

    const uint64_t pixels = uint64_t(source.width) * source.height;
    const bool scaled = max_w > 0 && max_h > 0;
    // PNG and TIFF can stream strips/rows and JPEG/WebP support native reduction.
    // Unscaled full-size decodes still enforce bounded RAM limits (use TileManager for deep zoom).
    if ((!scaled && pixels > 64000000) || (!scaled && source.format == ImageFormat::TIFF && pixels > 16000000) ||
        ((source.format == ImageFormat::AVIF || source.format == ImageFormat::JXL ||
          source.format == ImageFormat::HEIF) && pixels > 64000000) ||
        (source.format == ImageFormat::OTHER && (!scaled || !source.supports_tiles) && pixels > 32000000)) {
        result.status = DecodeStatus::TOO_LARGE;
        result.error = "This image exceeds the decoder memory limit; a smaller copy is required.";
        return result;
    }
    uint64_t estimate = pixels * 8 + 1024 * 1024;
    if (source.format == ImageFormat::JPEG && scaled) {
        unsigned scale = 1;
        while (scale < 8 && source.width / (scale * 2) >= unsigned(max_w) && source.height / (scale * 2) >= unsigned(max_h)) scale *= 2;
        estimate = pixels / (scale * scale) * 8 + 1024 * 1024;
    } else if (source.format == ImageFormat::PNG && source.supports_tiles) {
        const double scale = scaled ? std::min({1.0, double(max_w) / source.width, double(max_h) / source.height}) : 1;
        estimate = uint64_t(std::max(1, int(source.width * scale))) * std::max(1, int(source.height * scale)) * 6 + uint64_t(source.width) * 40 + 1024 * 1024;
    } else if (source.format == ImageFormat::TIFF) {
        if (scaled) {
            const double sc = std::min({1.0, double(max_w) / source.width, double(max_h) / source.height});
            estimate = uint64_t(std::max(1, int(source.width * sc))) *
                       uint64_t(std::max(1, int(source.height * sc))) * 20 +
                       uint64_t(source.width) * 512 + 4 * 1024 * 1024;
        } else {
            estimate = pixels * 16 + 1024 * 1024;
        }
    } else if (source.format == ImageFormat::WEBP) {
        if (scaled) {
            const double sc = std::min({1.0, double(max_w) / source.width, double(max_h) / source.height});
            estimate = uint64_t(std::max(1, int(source.width * sc))) *
                       uint64_t(std::max(1, int(source.height * sc))) * 6 +
                       before.size + 4 * 1024 * 1024;
        } else {
            estimate += before.size;
        }
    } else if (source.format == ImageFormat::JP2) {
        if (scaled) {
            const double sc = std::min({1.0, double(max_w) / source.width, double(max_h) / source.height});
            estimate = uint64_t(std::max(1, int(source.width * sc))) *
                       uint64_t(std::max(1, int(source.height * sc))) * 24 +
                       uint64_t(source.width) * 1024 + 8 * 1024 * 1024;
        } else {
            estimate = pixels * 16 + 8 * 1024 * 1024;
        }
    } else if (source.format == ImageFormat::OTHER && source.supports_tiles && scaled) {
        const double sc = std::min({1.0, double(max_w) / source.width, double(max_h) / source.height});
        estimate = uint64_t(std::max(1, int(source.width * sc))) *
                   uint64_t(std::max(1, int(source.height * sc))) * 20 +
                   uint64_t(source.width) * 8 + 1024 * 1024;
    }
    WorkPermit work(cancelled);
    if (!work) { result.status = DecodeStatus::CANCELLED; return result; }
    auto memory = ByteBudget::decode().acquire(estimate, cancelled);
    if (!memory) {
        result.status = stopped() ? DecodeStatus::CANCELLED : DecodeStatus::TOO_LARGE;
        result.error = "Image decoding exceeds the shared memory budget.";
        return result;
    }
    try {
        bool ok = false;
        int tw = max_w, th = max_h;
        if (source.orientation >= 5) std::swap(tw, th);
        switch (source.format) {
        case ImageFormat::JPEG: ok = load_jpeg_scaled(path, tw, th, result.rgb, result.width, result.height); break;
        case ImageFormat::PNG: ok = load_png_file(path, tw, th, result.rgb, result.width, result.height, nullptr, nullptr, cancelled); break;
        case ImageFormat::WEBP: ok = load_webp_file(path, tw, th, result.rgb, result.width, result.height); break;
        case ImageFormat::TIFF: ok = load_tiff_file(path, tw, th, result.rgb, result.width, result.height, nullptr, nullptr, cancelled); break;
#ifdef PICEXPLORE_HAVE_OPENJPEG
        case ImageFormat::JP2:  ok = load_jp2_file(path, tw, th, result.rgb, result.width, result.height, cancelled); break;
#endif
#ifdef PICEXPLORE_HAVE_AVIF
        case ImageFormat::AVIF: ok = load_avif_file(path, result.rgb, result.width, result.height); break;
#endif
#ifdef PICEXPLORE_HAVE_JXL
        case ImageFormat::JXL:  ok = load_jxl_file(path, result.rgb, result.width, result.height); break;
#endif
#ifdef PICEXPLORE_HAVE_HEIF
        case ImageFormat::HEIF: ok = load_heif_file(path, result.rgb, result.width, result.height); break;
#endif
        case ImageFormat::DJVU:
            ok = default_djvu_image_provider().decode_page(path, 1, tw, th, result.rgb, result.width, result.height, cancelled);
            break;
        default: {
            if (scaled && source.supports_tiles &&
                load_bmp_scaled_streaming_file(path, tw, th, result.rgb, result.width, result.height, cancelled)) {
                ok = true;
            } else if (pixels <= 32000000ULL) {
                int channels;
                auto* data = stbi_load(path.c_str(), &result.width, &result.height, &channels, 3);
                if (data) {
                    result.rgb.assign(data, data + size_t(result.width) * result.height * 3);
                    stbi_image_free(data); ok = true;
                }
            }
        }
        }
        if (ok) {
            orient_rgb(result.rgb, result.width, result.height, source.orientation);
            if (scaled && (result.width > max_w || result.height > max_h)) {
                const double scale = std::min(double(max_w) / result.width, double(max_h) / result.height);
                const int w = std::max(1, int(result.width * scale)), h = std::max(1, int(result.height * scale));
                std::vector<uint8_t> resized(size_t(w) * h * 3);
                ok = stbir_resize_uint8_linear(result.rgb.data(), result.width, result.height, 0,
                    resized.data(), w, h, 0, STBIR_RGB) != nullptr;
                result.rgb = std::move(resized); result.width = w; result.height = h;
            }
        }
        if (stopped()) result.status = DecodeStatus::CANCELLED;
        else if (!read_file_stamp(path, after) || before != after) result.status = DecodeStatus::SOURCE_CHANGED;
        else if (ok && result.width > 0 && result.height > 0 && result.rgb.size() == size_t(result.width) * result.height * 3)
            result.status = DecodeStatus::READY;
        if (!result) {
            result.rgb.clear();
            result.error = result.status == DecodeStatus::SOURCE_CHANGED ? "Image changed while it was being decoded; retry." :
                "Cannot decode " + path + ". It may be damaged, incomplete, or too large for this decoder.";
        }
    } catch (const std::exception& e) { result.rgb.clear(); result.error = e.what(); }
    return result;
}

#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <cerrno>
#include <cstring>

bool find_executable_in_path(const std::string& exe_name) {
    if (exe_name.empty()) return false;
    namespace fs = std::filesystem;
    auto is_exec_file = [](const fs::path& p) {
        std::error_code ec;
        return fs::exists(p, ec) && !fs::is_directory(p, ec) && access(p.c_str(), X_OK) == 0;
    };
    if (exe_name.find('/') != std::string::npos) {
        return is_exec_file(exe_name);
    }
    const char* path_env = getenv("PATH");
    if (!path_env) return false;
    std::string_view sv(path_env);
    size_t start = 0;
    while (start <= sv.size()) {
        size_t end = sv.find(':', start);
        std::string_view dir = (end == std::string_view::npos) ? sv.substr(start) : sv.substr(start, end - start);
        if (!dir.empty() && is_exec_file(fs::path(dir) / exe_name)) {
            return true;
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return false;
}

std::vector<ExternalEditorInfo> detect_external_editors(const std::string& custom_editor) {
    static const ExternalEditorInfo candidates[] = {
        {"GIMP", "gimp"},
        {"Krita", "krita"},
        {"Darktable", "darktable"},
        {"RawTherapee", "rawtherapee"},
        {"Inkscape", "inkscape"},
        {"Pinta", "pinta"},
        {"MyPaint", "mypaint"},
        {"LazPaint", "lazpaint"},
        {"ImageMagick (display)", "display"},
        {"System Default (xdg-open)", "xdg-open"},
    };
    std::vector<ExternalEditorInfo> found;
    if (!custom_editor.empty()) {
        found.push_back({"Custom (" + custom_editor + ")", custom_editor});
    }
    for (const auto& c : candidates) {
        if (c.command == custom_editor) continue;
        if (find_executable_in_path(c.command)) {
            found.push_back(c);
        }
    }
    return found;
}

std::vector<std::string> split_command_args(const std::string& command_str, const std::string& filepath) {
    std::vector<std::string> tokens;
    std::string cur;
    bool in_token = false;
    char quote = 0;

    for (size_t i = 0; i < command_str.size(); ++i) {
        char c = command_str[i];
        if (quote != 0) {
            if (c == '\\' && quote == '"' && i + 1 < command_str.size()) {
                cur.push_back(command_str[++i]);
            } else if (c == quote) {
                quote = 0;
            } else {
                cur.push_back(c);
            }
            in_token = true;
        } else if (c == '\'' || c == '"') {
            quote = c;
            in_token = true;
        } else if (c == '\\' && i + 1 < command_str.size()) {
            cur.push_back(command_str[++i]);
            in_token = true;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (in_token) {
                tokens.push_back(std::move(cur));
                cur.clear();
                in_token = false;
            }
        } else {
            cur.push_back(c);
            in_token = true;
        }
    }
    if (in_token) {
        tokens.push_back(std::move(cur));
    }
    if (tokens.empty()) return tokens;

    bool replaced = false;
    for (auto& tok : tokens) {
        size_t pos = 0;
        while ((pos = tok.find("%f", pos)) != std::string::npos) {
            tok.replace(pos, 2, filepath);
            pos += filepath.size();
            replaced = true;
        }
        pos = 0;
        while ((pos = tok.find("{}", pos)) != std::string::npos) {
            tok.replace(pos, 2, filepath);
            pos += filepath.size();
            replaced = true;
        }
    }
    if (!replaced && !filepath.empty()) {
        tokens.push_back(filepath);
    }
    return tokens;
}

bool launch_external_editor(const std::string& command_str, const std::string& filepath, std::string* error_out) {
    if (filepath.empty()) {
        if (error_out) *error_out = "No image file path specified.";
        return false;
    }
    auto args = split_command_args(command_str, filepath);
    if (args.empty() || args[0].empty()) {
        if (error_out) *error_out = "No editor command specified.";
        return false;
    }

    // Build argv before fork() so the child performs no heap allocations (async-signal-safe).
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        if (error_out) *error_out = std::strerror(errno);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        close(pfd[0]);
        close(pfd[1]);
        if (error_out) *error_out = std::strerror(err);
        return false;
    }

    if (pid == 0) {
        close(pfd[0]);
        setsid();
        pid_t grandchild = fork();
        if (grandchild < 0) {
            int err = errno;
            ssize_t wr = write(pfd[1], &err, sizeof(err));
            (void)wr;
            _exit(127);
        }
        if (grandchild > 0) {
            _exit(0);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execvp(argv[0], argv.data());
        int err = errno;
        ssize_t wr = write(pfd[1], &err, sizeof(err));
        (void)wr;
        _exit(127);
    }

    close(pfd[1]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    int child_err = 0;
    ssize_t n = read(pfd[0], &child_err, sizeof(child_err));
    close(pfd[0]);
    if (n > 0) {
        if (error_out) *error_out = std::strerror(child_err);
        return false;
    }
    return true;
}

bool open_with_system_default(const std::string& filepath, std::string* error_out) {
    if (filepath.empty()) {
        if (error_out) *error_out = "No file path specified.";
        return false;
    }
#if defined(__APPLE__)
    return launch_external_editor("open", filepath, error_out);
#elif defined(_WIN32)
    return launch_external_editor("cmd /c start \"\"", filepath, error_out);
#else
    return launch_external_editor("xdg-open", filepath, error_out);
#endif
}

#include <glob.h>
#include <fnmatch.h>
#include <unordered_set>

namespace {
bool has_glob_chars(const std::string& s) {
    return s.find_first_of("*?[{") != std::string::npos;
}

void collect_directory_images(const std::string& dir, bool recursive,
                              bool include_pdfs, bool include_office, bool include_archives,
                              std::vector<std::string>& out,
                              std::unordered_set<std::string>& seen) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto accepts = [&](const std::string& p) {
        if (is_cache_or_db_path(p)) return false;
        if (is_image_file(p)) return true;
        const ContainerKind ck = classify_container_file(p);
        if (ck == ContainerKind::Djvu) return true;
        if (ck == ContainerKind::Pdf) return include_pdfs;
        if (ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) return include_office;
        if (ck == ContainerKind::Archive) return include_archives;
        return false;
    };
    if (recursive) {
        fs::recursive_directory_iterator it(dir, fs::directory_options::none, ec), end;
        while (it != end && !ec) {
            const auto& entry = *it;
            std::string p = entry.path().lexically_normal().string();
            std::error_code type_ec;
            if (entry.is_directory(type_ec)) {
                if (is_cache_or_db_path(p) ||
                    is_ignored_directory_name(entry.path().filename().string())) {
                    it.disable_recursion_pending();
                }
            } else if (entry.is_regular_file(type_ec)) {
                if (accepts(p)) {
                    std::string norm = normalize_path(p);
                    if (seen.insert(norm).second) out.push_back(norm);
                }
            }
            it.increment(ec);
        }
    } else {
        fs::directory_iterator it(dir, fs::directory_options::none, ec), end;
        while (it != end && !ec) {
            const auto& entry = *it;
            std::string p = entry.path().lexically_normal().string();
            std::error_code type_ec;
            if (entry.is_regular_file(type_ec) && accepts(p)) {
                std::string norm = normalize_path(p);
                if (seen.insert(norm).second) out.push_back(norm);
            }
            it.increment(ec);
        }
    }
}

void expand_glob_pattern(const std::string& pattern, std::vector<std::string>& matches) {
    namespace fs = std::filesystem;
    size_t dstar = pattern.find("**");
    if (dstar != std::string::npos) {
        std::string prefix = pattern.substr(0, dstar);
        size_t slash = prefix.find_last_of("/\\");
        std::string base_dir = (slash == std::string::npos) ? "." : (slash == 0 ? "/" : prefix.substr(0, slash));
        std::string rel_pat = (slash == std::string::npos) ? pattern : pattern.substr(slash + 1);
        std::string zero_sub_pat = rel_pat;
        size_t ds_pos = 0;
        while ((ds_pos = zero_sub_pat.find("**/", ds_pos)) != std::string::npos) {
            zero_sub_pat.erase(ds_pos, 3);
        }

        std::error_code ec;
        fs::recursive_directory_iterator it(base_dir, fs::directory_options::none, ec), end;
        while (it != end && !ec) {
            std::string full = it->path().lexically_normal().string();
            if (is_cache_or_db_path(full)) {
                std::error_code tec;
                if (it->is_directory(tec)) it.disable_recursion_pending();
                it.increment(ec);
                continue;
            }
            {
                std::error_code tec;
                if (it->is_directory(tec) &&
                    is_ignored_directory_name(it->path().filename().string())) {
                    it.disable_recursion_pending();
                    it.increment(ec);
                    continue;
                }
            }
            std::string rel = fs::path(full).lexically_relative(base_dir).string();
            if (fnmatch(rel_pat.c_str(), rel.c_str(), 0) == 0 ||
                fnmatch(zero_sub_pat.c_str(), rel.c_str(), 0) == 0) {
                matches.push_back(full);
            }
            it.increment(ec);
        }
        return;
    }

    std::vector<std::string> glob_matches;
    if (platform::expand_glob(pattern, glob_matches)) {
        matches.insert(matches.end(),
                       std::make_move_iterator(glob_matches.begin()),
                       std::make_move_iterator(glob_matches.end()));
    }
}

std::string common_parent_directory(const std::vector<std::string>& files) {
    namespace fs = std::filesystem;
    if (files.empty()) return normalize_path(".");
    fs::path common = fs::path(files[0]).parent_path();
    for (size_t i = 1; i < files.size(); ++i) {
        fs::path p = fs::path(files[i]).parent_path();
        fs::path prefix;
        auto it1 = common.begin();
        auto it2 = p.begin();
        while (it1 != common.end() && it2 != p.end() && *it1 == *it2) {
            prefix /= *it1;
            ++it1;
            ++it2;
        }
        common = prefix;
    }
    return common.empty() ? normalize_path(".") : common.lexically_normal().string();
}
} // namespace

InputSelection resolve_input_targets(const std::vector<std::string>& raw_inputs,
                                     bool no_recurse,
                                     const std::string& fallback_directory,
                                     bool include_pdfs,
                                     bool include_office,
                                     bool include_archives) {
    namespace fs = std::filesystem;
    InputSelection sel;
    sel.recursive = !no_recurse;
    sel.include_pdfs = include_pdfs;
    sel.include_office = include_office;
    sel.include_archives = include_archives;

    if (raw_inputs.empty()) {
        sel.explicit_selection = false;
        std::string dir = (!no_recurse && !fallback_directory.empty()) ? fallback_directory : ".";
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
            sel.error = "Directory does not exist: " + dir;
            return sel;
        }
        sel.root_directory = normalize_path(dir);
        return sel;
    }

    if (raw_inputs.size() == 1) {
        std::error_code ec;
        if (fs::exists(raw_inputs[0], ec) && fs::is_directory(raw_inputs[0], ec)) {
            sel.root_directory = normalize_path(raw_inputs[0]);
            sel.explicit_selection = false;
            return sel;
        }
    }

    sel.explicit_selection = true;
    std::unordered_set<std::string> seen;
    auto accepts_file = [&](const std::string& p) {
        if (is_cache_or_db_path(p)) return false;
        if (is_image_file(p)) return true;
        const ContainerKind ck = classify_container_file(p);
        if (ck == ContainerKind::Djvu) return true;
        if (ck == ContainerKind::Pdf) return include_pdfs;
        if (ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) return include_office;
        if (ck == ContainerKind::Archive) return include_archives;
        return false;
    };

    for (const auto& arg : raw_inputs) {
        std::error_code ec;
        // Always check literal path existence first so paths with '[' or '{' open directly.
        if (fs::exists(arg, ec)) {
            if (fs::is_regular_file(arg, ec)) {
                if (accepts_file(arg)) {
                    std::string norm = normalize_path(arg);
                    if (seen.insert(norm).second) sel.files.push_back(norm);
                }
            } else if (fs::is_directory(arg, ec)) {
                collect_directory_images(normalize_path(arg), !no_recurse,
                                         include_pdfs, include_office, include_archives, sel.files, seen);
            }
        } else {
            std::vector<std::string> matches;
            expand_glob_pattern(arg, matches);
            if (matches.empty() && !has_glob_chars(arg)) {
                sel.error = "Path does not exist: " + arg;
                return sel;
            }
            for (const auto& m : matches) {
                std::error_code mec;
                if (fs::is_regular_file(m, mec)) {
                    if (accepts_file(m)) {
                        std::string norm = normalize_path(m);
                        if (seen.insert(norm).second) sel.files.push_back(norm);
                    }
                } else if (fs::is_directory(m, mec)) {
                    collect_directory_images(normalize_path(m), !no_recurse,
                                             include_pdfs, include_office, include_archives, sel.files, seen);
                }
            }
        }
    }

    std::sort(sel.files.begin(), sel.files.end());
    if (sel.files.empty()) {
        sel.error = "No matching image files found.";
        return sel;
    }
    sel.root_directory = common_parent_directory(sel.files);
    return sel;
}
