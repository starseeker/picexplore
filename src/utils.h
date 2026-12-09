/*
 * utils.h - Utility functions for picscan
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

#pragma once

#include <chrono>
#include <string>
#include <map>
#include <iostream>
#include <iomanip>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <cstdint>
#include <atomic>
#include <string_view>

// Filesystem identity and freshness belong to a path, not to shared image content.
struct FileStamp {
    uint64_t device = 0, inode = 0, size = 0;
    int64_t modified_ns = 0, changed_ns = 0;
    bool valid = false;
    bool operator==(const FileStamp& other) const {
        return valid && other.valid && device == other.device && inode == other.inode &&
            size == other.size && modified_ns == other.modified_ns && changed_ns == other.changed_ns;
    }
    bool operator!=(const FileStamp& other) const { return !(*this == other); }
};
bool read_file_stamp(const std::string& path, FileStamp& stamp);
std::string normalize_path(const std::string& path);
bool path_is_within(const std::string& path, const std::string& directory);
bool normalized_path_is_within(std::string_view path, std::string_view directory);

// Timer class for measuring execution time of different phases
class Timer {
    public:
	void start(const std::string& phase);
	void stop(const std::string& phase);
	void print_summary() const;

    private:
	std::map<std::string, std::chrono::milliseconds> phase_times_;
	std::map<std::string, std::chrono::high_resolution_clock::time_point> active_timers_;
};

// Status reporter for periodic updates
class StatusReporter {
    public:
	StatusReporter(int interval_seconds = 10);
	~StatusReporter();

	void update_status(const std::string& message);
	void set_total_count(int total);
	void set_current_count(int current);
	void start();
	void stop();

    private:
	void report_thread();

	int interval_seconds_;
	std::string current_status_;
	int total_count_;
	int current_count_;
	bool running_;
	std::thread reporter_thread_;
	std::mutex status_mutex_;
	std::condition_variable stop_cv_;
};

// Utility functions
std::vector<uint8_t> encode_jpeg(const unsigned char* rgb_data, int width, int height, int quality = 90);
bool decode_jpeg_memory(const uint8_t* jpeg_data, size_t jpeg_size, std::vector<uint8_t>& rgb_data,
                        int& width, int& height, bool fast = false);
enum class ContainerKind {
    NotContainer,
    Pdf,        // .pdf
    Djvu,       // .djvu, .djv
    MultiTiff,  // multi-page .tif / .tiff
    OfficeZip,  // .odt, .odp, .ods, .odg, .docx, .pptx, .xlsx, .epub
    Archive,    // .zip, .cbz, .tar, .tar.gz, .tgz, .tar.bz2, .tbz2, .tar.xz, .txz, .tar.zst, .tzst, .7z, .cbt
    LegacyDoc   // Reserved for optional LibreOffice legacy docs (.doc, .ppt, .xls, .rtf, ...)
};

bool is_image_file(const std::string& filepath);
bool is_tiff_file(const std::string& filepath);
ContainerKind classify_container_file(const std::string& filepath);
bool is_pdf_file(const std::string& filepath);
bool is_djvu_file(const std::string& filepath);
bool is_office_container_file(const std::string& filepath);
bool is_archive_file(const std::string& filepath);
bool is_container_file(const std::string& filepath);
bool is_sequential_archive_file(const std::string& filepath);
std::string container_badge_label(const std::string& filepath);

// Virtual path addressing an embedded image inside a PDF, Office document, or archive container:
//   PDF:            <normalized_pdf_path>/p0001_obj0042.jpg
//   Office/Archive: <normalized_container_path>/<relative/member/path.jpg>
struct VirtualImagePath {
    bool is_virtual = false;
    ContainerKind kind = ContainerKind::NotContainer;
    std::string container_path;
    std::string member_path; // Relative path inside archive/office container
    int page = 0;            // PDF 1-based page number
    int obj_num = 0;         // PDF object number
    std::string ext;
};
std::string make_virtual_pdf_path(const std::string& pdf_path, int page, int obj_num, const std::string& ext);
std::string make_virtual_djvu_path(const std::string& djvu_path, int page);
std::string make_virtual_tiff_path(const std::string& tiff_path, int page);
std::string make_virtual_archive_path(const std::string& container_path, const std::string& member_path);
VirtualImagePath parse_virtual_image_path(const std::string& filepath);
int count_tiff_pages(const std::string& filepath);
bool compute_tiff_page_hash(const std::string& tiff_path, int page_1based, std::string& hash_out,
                            const std::atomic<bool>* cancelled = nullptr);

std::string get_picexplore_cache_dir(bool create_if_missing = false);
bool is_cache_or_db_path(const std::string& path, const std::string& db_path = "");
bool is_ignored_directory_name(std::string_view dir_name);
bool get_image_info(const std::string& filepath, int* width, int* height);
bool load_webp_file(const std::string& filepath, int target_w, int target_h, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h, int* orig_w = nullptr, int* orig_h = nullptr);
bool load_tiff_file(const std::string& filepath, int target_w, int target_h, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h, int* orig_w = nullptr, int* orig_h = nullptr, const std::atomic<bool>* cancelled = nullptr, int page_1based = 1);
bool load_png_file(const std::string& filepath, int target_w, int target_h, std::vector<uint8_t>& rgb_out, int& out_w, int& out_h, int* orig_w = nullptr, int* orig_h = nullptr, const std::atomic<bool>* cancelled = nullptr);
bool compute_file_hash(const std::string& filepath, std::string& hash_out, const std::atomic<bool>* cancelled = nullptr);
// Single-read helper for regular files <= 32 MB and virtual archive/office members:
// reads/extracts raw bytes once and computes XXH3-128 hash in memory.
// Returns false if the file is > 32 MB, is a PDF virtual path, or cannot be read.
bool read_and_hash_image_bytes(const std::string& filepath, std::vector<uint8_t>& bytes_out,
                               std::string& hash_out, const std::atomic<bool>* cancelled = nullptr);

// Local Variables:
// tab-width: 8
// mode: C++
// c-basic-offset: 4
// indent-tabs-mode: t
// c-file-style: "stroustrup"
// End:
// ex: shiftwidth=4 tabstop=8 cino=N-s

// All consumers share identification, orientation, and bounded decode policy.
enum class ImageFormat { UNKNOWN, JPEG, PNG, WEBP, TIFF, JP2, AVIF, JXL, HEIF, DJVU, RAW, SVG, OTHER };
struct ImageProbe {
    ImageFormat format = ImageFormat::UNKNOWN;
    int width = 0, height = 0, orientation = 1;
    uint64_t encoded_size = 0; // Optional stream size for embedded container images (0 = use file size)
    int64_t exif_timestamp = 0; // Unix epoch seconds from EXIF DateTimeOriginal/DateTimeDigitized (0 = unknown)
    bool supports_tiles = false;
    std::string error;
    explicit operator bool() const { return width > 0 && height > 0 && error.empty(); }
};
int64_t parse_exif_datetime_to_epoch(const std::string& dt);

struct AnimatedImageData {
    int width = 0;
    int height = 0;
    std::vector<std::vector<uint8_t>> frames_rgb;
    std::vector<int> delays_ms;
    explicit operator bool() const { return width > 0 && height > 0 && frames_rgb.size() > 1; }
};
bool decode_animation_frames(const std::string& path, AnimatedImageData& out,
                             size_t max_frames = 256,
                             uint64_t max_total_bytes = 96ULL * 1024 * 1024,
                             const std::atomic<bool>* cancelled = nullptr);
enum class DecodeStatus { READY, FAILED, CANCELLED, TOO_LARGE, SOURCE_CHANGED };
struct DecodeResult {
    DecodeStatus status = DecodeStatus::FAILED;
    ImageProbe source;
    std::vector<uint8_t> rgb;
    int width = 0, height = 0;
    std::string error;
    explicit operator bool() const { return status == DecodeStatus::READY; }
};
ImageProbe probe_image(const std::string& path);
ImageProbe probe_image_memory(const uint8_t* data, size_t size, const std::string& ext_hint = "");
DecodeResult decode_image(const std::string& path, int max_width = 0, int max_height = 0,
                          const std::atomic<bool>* cancelled = nullptr);
DecodeResult decode_image_memory(const uint8_t* data, size_t size, const std::string& ext_hint = "",
                                 int max_width = 0, int max_height = 0,
                                 const std::atomic<bool>* cancelled = nullptr);
void orient_rgb(std::vector<uint8_t>& rgb, int& width, int& height, int orientation);
bool load_jpeg_scaled(const std::string& path, int max_w, int max_h, std::vector<uint8_t>& rgb,
                      int& width, int& height, int* orig_w = nullptr, int* orig_h = nullptr);

struct ExternalEditorInfo {
    std::string label;
    std::string command;
};
bool find_executable_in_path(const std::string& exe_name);
std::vector<ExternalEditorInfo> detect_external_editors(const std::string& custom_editor = "");
std::vector<std::string> split_command_args(const std::string& command_str, const std::string& filepath);
bool launch_external_editor(const std::string& command_str, const std::string& filepath, std::string* error_out = nullptr);
bool open_with_system_default(const std::string& filepath, std::string* error_out = nullptr);

struct InputSelection {
    std::string root_directory;
    bool recursive = true;
    bool include_pdfs = true;
    bool include_office = true;
    bool include_archives = true;
    bool explicit_selection = false;
    std::vector<std::string> files;
    std::string error;
};
InputSelection resolve_input_targets(const std::vector<std::string>& raw_inputs,
                                     bool no_recurse,
                                     const std::string& fallback_directory = "",
                                     bool include_pdfs = true,
                                     bool include_office = true,
                                     bool include_archives = true);
