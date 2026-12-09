/*
 * pdfimg.hpp - Modern C++ header-only PDF writer for embedding image buffers as pages.
 *
 * Features strict PDF 1.4 compliance for compatibility with all PDF viewers.
 * Supports multiple compression methods with compile-time toggles.
 *
 * Compression Support:
 * - Flate (zlib/deflate) compression using integrated miniz (ENABLE_MINIZ_COMPRESSION)
 * - JPEG compression using integrated toojpeg (ENABLE_TOOJPEG_COMPRESSION)
 * - No compression (always available)
 *
 * Modern C++ features:
 * - Header-only design with all implementation inline
 * - RAII for automatic resource management
 * - std::vector and std::string for dynamic data
 * - Smart pointers for safe memory management
 * - Namespaces for organization
 * - Exception safety and const-correctness
 *
 * Derived from PDFGen (https://github.com/AndreRenaud/PDFGen)
 *
 * Copyright (c) 2017, Andre Renaud
 * Copyright (c) 2024, Modern C++ adaptation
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

#include <vector>
#include <string>
#include <memory>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <cstdint>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <zlib.h>
#include "../utils.h"

// X11's <X11/X.h> defines `#define None 0L`, which collides with CompressionType::None.
#ifdef None
#undef None
#endif

namespace pdfimg {

// Image compression types
enum class CompressionType {
    None = 0,
    Flate,
    JPEG
};

// Exception class for PDF generation errors
class PDFException : public std::runtime_error {
public:
    explicit PDFException(const std::string& message) : std::runtime_error(message) {}
};

// Forward declarations
class PDFDocument;

// Image data container
class ImageData {
private:
    std::vector<uint8_t> data_;
    int width_;
    int height_;
    bool is_rgb_;
    CompressionType compression_;
    std::string filter_name_;

public:
    ImageData(const std::vector<uint8_t>& data, int width, int height, bool is_rgb,
              CompressionType compression = CompressionType::None,
              const std::string& filter_name = "")
        : data_(data), width_(width), height_(height), is_rgb_(is_rgb),
          compression_(compression), filter_name_(filter_name) {}

    // Move constructor for efficiency
    ImageData(std::vector<uint8_t>&& data, int width, int height, bool is_rgb,
              CompressionType compression = CompressionType::None,
              const std::string& filter_name = "")
        : data_(std::move(data)), width_(width), height_(height), is_rgb_(is_rgb),
          compression_(compression), filter_name_(filter_name) {}

    const std::vector<uint8_t>& data() const { return data_; }
    int width() const { return width_; }
    int height() const { return height_; }
    bool is_rgb() const { return is_rgb_; }
    CompressionType compression() const { return compression_; }
    const std::string& filter_name() const { return filter_name_; }

    size_t size() const { return data_.size(); }
};

// Image compressor interface
class ImageCompressor {
public:
    virtual ~ImageCompressor() = default;
    virtual std::unique_ptr<ImageData> compress(const uint8_t* raw_data, int width, int height,
                                                int stride, bool is_rgb) = 0;
};

// Flate (zlib) compressor using zlib
class FlateCompressor : public ImageCompressor {
public:
    std::unique_ptr<ImageData> compress(const uint8_t* raw_data, int width, int height,
                                        int stride, bool is_rgb) override {
        const int bytes_per_pixel = is_rgb ? 3 : 1;
        const size_t raw_size = static_cast<size_t>(width) * height * bytes_per_pixel;
        const uint8_t* src_ptr = raw_data;
        std::vector<uint8_t> uncompressed_data;

        if (stride != width * bytes_per_pixel) {
            uncompressed_data.reserve(raw_size);
            for (int y = 0; y < height; ++y) {
                const uint8_t* row_start = raw_data + static_cast<size_t>(y) * stride;
                uncompressed_data.insert(uncompressed_data.end(), row_start,
                                         row_start + width * bytes_per_pixel);
            }
            src_ptr = uncompressed_data.data();
        }

        uLongf compressed_size = compressBound(static_cast<uLong>(raw_size));
        std::vector<uint8_t> compressed_data(compressed_size);

        int result = compress2(compressed_data.data(), &compressed_size,
                               src_ptr, static_cast<uLong>(raw_size), 6);

        if (result != Z_OK) {
            throw PDFException("Flate compression failed");
        }

        compressed_data.resize(compressed_size);

        return std::make_unique<ImageData>(std::move(compressed_data), width, height,
                                           is_rgb, CompressionType::Flate, " /Filter /FlateDecode");
    }
};

// JPEG compressor using shared libjpeg encoder
class JPEGCompressor : public ImageCompressor {
public:
    explicit JPEGCompressor(int quality = 85) : quality_(std::clamp(quality, 1, 100)) {}

    std::unique_ptr<ImageData> compress(const uint8_t* raw_data, int width, int height,
                                        int stride, bool is_rgb) override {
        std::vector<uint8_t> rgb_data;
        const uint8_t* rgb_ptr = raw_data;

        if (!is_rgb || stride != width * 3) {
            rgb_data.resize(static_cast<size_t>(width) * height * 3);
            for (int y = 0; y < height; ++y) {
                const uint8_t* row_start = raw_data + static_cast<size_t>(y) * stride;
                uint8_t* dst_row = rgb_data.data() + static_cast<size_t>(y) * width * 3;
                if (is_rgb) {
                    std::copy(row_start, row_start + width * 3, dst_row);
                } else {
                    for (int x = 0; x < width; ++x) {
                        dst_row[x * 3 + 0] = row_start[x];
                        dst_row[x * 3 + 1] = row_start[x];
                        dst_row[x * 3 + 2] = row_start[x];
                    }
                }
            }
            rgb_ptr = rgb_data.data();
        }

        auto jpeg_bytes = encode_jpeg(rgb_ptr, width, height, quality_);
        if (jpeg_bytes.empty()) {
            throw PDFException("JPEG compression failed");
        }

        return std::make_unique<ImageData>(std::move(jpeg_bytes), width, height,
                                           true, CompressionType::JPEG, " /Filter /DCTDecode");
    }

private:
    int quality_ = 85;
};

// No compression compressor (identity)
class NoCompressor : public ImageCompressor {
public:
    std::unique_ptr<ImageData> compress(const uint8_t* raw_data, int width, int height,
                                        int stride, bool is_rgb) override {
        const int bytes_per_pixel = is_rgb ? 3 : 1;
        std::vector<uint8_t> image_data;
        image_data.reserve(width * height * bytes_per_pixel);

        // Copy data row by row, handling stride
        for (int y = 0; y < height; ++y) {
            const uint8_t* row_start = raw_data + y * stride;
            image_data.insert(image_data.end(), row_start,
                            row_start + width * bytes_per_pixel);
        }

        return std::make_unique<ImageData>(std::move(image_data), width, height,
                                          is_rgb, CompressionType::None, "");
    }
};

// PDF Document class
class PDFDocument {
private:
    static constexpr int PAGES_OBJ_ID = 1;
    static constexpr int CATALOG_OBJ_ID = 2;

    std::vector<uint8_t> data_;
    std::ofstream stream_file_;
    std::string stream_path_;
    bool stream_mode_ = false;
    size_t bytes_written_ = 0;
    std::vector<size_t> object_offsets_; // Indexed by (obj_id - 1) for strict xref order
    std::vector<int> page_objects_;
    size_t xref_offset_;
    int next_object_id_;
    bool finalized_ = false;

    static std::string format_real(double v, int precision = 2) {
        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        oss << std::fixed << std::setprecision(precision) << v;
        return oss.str();
    }

    size_t current_offset() const {
        return stream_mode_ ? bytes_written_ : data_.size();
    }

    void reserve_capacity(size_t additional_size) {
        if (stream_mode_) return;
        if (data_.capacity() < data_.size() + additional_size) {
            data_.reserve(std::max(data_.capacity() * 2, data_.size() + additional_size));
        }
    }

    void append_bytes(const void* ptr, size_t len) {
        if (len == 0) return;
        if (stream_mode_) {
            stream_file_.write(reinterpret_cast<const char*>(ptr), static_cast<std::streamsize>(len));
            if (!stream_file_.good()) {
                throw PDFException("Failed writing PDF stream to disk");
            }
            bytes_written_ += len;
        } else {
            reserve_capacity(len);
            const auto* b = reinterpret_cast<const uint8_t*>(ptr);
            data_.insert(data_.end(), b, b + len);
        }
    }

    void append_string(const std::string& str) {
        append_bytes(str.data(), str.size());
    }

    void append_formatted(const char* format, ...) {
        va_list args;
        va_start(args, format);

        va_list args_copy;
        va_copy(args_copy, args);
        int size = vsnprintf(nullptr, 0, format, args_copy);
        va_end(args_copy);

        if (size < 0) {
            va_end(args);
            throw PDFException("Format string error");
        }

        std::vector<char> buffer(size + 1);
        vsnprintf(buffer.data(), buffer.size(), format, args);
        va_end(args);

        append_bytes(buffer.data(), static_cast<size_t>(size));
    }

    void set_object_offset(int obj_id) {
        if (obj_id <= 0) return;
        const size_t idx = static_cast<size_t>(obj_id - 1);
        if (object_offsets_.size() <= idx) {
            object_offsets_.resize(idx + 1, 0);
        }
        object_offsets_[idx] = current_offset();
    }

    void write_header() {
        // PDF 1.4 header + binary comment marker per PDF spec
        append_string("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");
    }

public:
    PDFDocument() : xref_offset_(0), next_object_id_(CATALOG_OBJ_ID + 1) {
        data_.reserve(4096);
        object_offsets_.assign(CATALOG_OBJ_ID, 0);
        page_objects_.reserve(16);
        write_header();
    }

    ~PDFDocument() {
        // Clean up partial output if streaming was aborted before finish().
        if (stream_mode_ && !finalized_) {
            if (stream_file_.is_open()) stream_file_.close();
            if (!stream_path_.empty()) {
                std::error_code ec;
                std::filesystem::remove(stream_path_, ec);
            }
        }
    }

    // Open a disk file for direct page streaming (avoids buffering multi-page PDFs in RAM).
    // Must be called before adding any pages.
    bool open_stream(const std::string& filename) {
        if (!page_objects_.empty() || stream_mode_) return false;
        stream_file_.open(filename, std::ios::binary | std::ios::trunc);
        if (!stream_file_.is_open()) return false;
        stream_path_ = filename;
        stream_mode_ = true;
        bytes_written_ = 0;
        std::vector<uint8_t>().swap(data_);
        object_offsets_.assign(CATALOG_OBJ_ID, 0);
        next_object_id_ = CATALOG_OBJ_ID + 1;
        finalized_ = false;
        try {
            write_header();
        } catch (...) {
            stream_file_.close();
            std::error_code ec;
            std::filesystem::remove(stream_path_, ec);
            stream_mode_ = false;
            stream_path_.clear();
            return false;
        }
        return true;
    }

    // Disable copy constructor and assignment (move-only class)
    PDFDocument(const PDFDocument&) = delete;
    PDFDocument& operator=(const PDFDocument&) = delete;

    // Enable move constructor and assignment
    PDFDocument(PDFDocument&&) = default;
    PDFDocument& operator=(PDFDocument&&) = default;

    // Add an image page using pre-compressed image data
    void add_image_page(const ImageData& image_data, double dpi = 72.0) {
        // PDF units: 1/72 inch
        const double page_width = image_data.width() * 72.0 / dpi;
        const double page_height = image_data.height() * 72.0 / dpi;
        const std::string w_str = format_real(page_width, 2);
        const std::string h_str = format_real(page_height, 2);

        // Assign object IDs
        const int img_obj = next_object_id_++;
        const int content_obj = next_object_id_++;
        const int page_obj = next_object_id_++;

        // Add image object
        set_object_offset(img_obj);
        append_formatted("%d 0 obj\n", img_obj);
        append_formatted("<< /Type /XObject /Subtype /Image /Width %d /Height %d "
                        "/ColorSpace /Device%s /BitsPerComponent 8%s /Length %zu >>\nstream\n",
                        image_data.width(), image_data.height(),
                        image_data.is_rgb() ? "RGB" : "Gray",
                        image_data.filter_name().c_str(), image_data.size());

        // Add image data (streamed directly to disk when in stream mode)
        append_bytes(image_data.data().data(), image_data.size());
        append_string("\nendstream\nendobj\n");

        // Add content stream (locale-independent decimal formatting)
        std::ostringstream content_stream;
        content_stream.imbue(std::locale::classic());
        content_stream << "q\n" << w_str << " 0 0 " << h_str << " 0 0 cm\n/Im0 Do\nQ\n";
        const std::string content_str = content_stream.str();

        set_object_offset(content_obj);
        append_formatted("%d 0 obj\n<< /Length %zu >>\nstream\n", content_obj, content_str.size());
        append_string(content_str);
        append_string("endstream\nendobj\n");

        // Add page object (includes required /Parent reference per PDF 1.4 spec)
        set_object_offset(page_obj);
        append_formatted("%d 0 obj\n"
                        "<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %s %s] "
                        "/Contents %d 0 R /Resources << /XObject <</Im0 %d 0 R>> >> >>\nendobj\n",
                        page_obj, PAGES_OBJ_ID, w_str.c_str(), h_str.c_str(), content_obj, img_obj);

        page_objects_.push_back(page_obj);
    }

    // Add an image page from raw image data with specified compression
    void add_image_page(const uint8_t* raw_data, int width, int height, int stride,
                       bool is_rgb, CompressionType compression = CompressionType::None,
                       double dpi = 72.0, int jpeg_quality = 85) {
        std::unique_ptr<ImageCompressor> compressor;

        switch (compression) {
            case CompressionType::Flate:
                compressor = std::make_unique<FlateCompressor>();
                break;
            case CompressionType::JPEG:
                compressor = std::make_unique<JPEGCompressor>(jpeg_quality);
                break;
            case CompressionType::None:
            default:
                compressor = std::make_unique<NoCompressor>();
                break;
        }

        auto compressed_image = compressor->compress(raw_data, width, height, stride, is_rgb);
        add_image_page(*compressed_image, dpi);
    }

    // Finalize and close a disk-streamed PDF.
    bool finish() {
        if (!stream_mode_) return false;
        try {
            if (!finalized_) {
                finalize_pdf();
            }
            stream_file_.flush();
            bool ok = stream_file_.good();
            stream_file_.close();
            if (!ok) {
                std::error_code ec;
                std::filesystem::remove(stream_path_, ec);
            }
            return ok;
        } catch (const std::exception&) {
            if (stream_file_.is_open()) stream_file_.close();
            std::error_code ec;
            std::filesystem::remove(stream_path_, ec);
            return false;
        }
    }

    // Save PDF to file (works in both in-memory and disk-streamed modes)
    bool save(const std::string& filename) {
        if (stream_mode_) {
            return finish();
        }
        try {
            if (!finalized_) {
                finalize_pdf();
            }

            std::ofstream file(filename, std::ios::binary);
            if (!file) {
                return false;
            }

            file.write(reinterpret_cast<const char*>(data_.data()), data_.size());
            return file.good();
        } catch (const std::exception&) {
            return false;
        }
    }

private:
    void finalize_pdf() {
        if (page_objects_.empty()) {
            throw PDFException("No pages added to PDF");
        }

        // Emit reserved Pages object (ID 1)
        set_object_offset(PAGES_OBJ_ID);
        append_formatted("%d 0 obj\n<< /Type /Pages /Kids [", PAGES_OBJ_ID);
        for (int page_obj : page_objects_) {
            append_formatted("%d 0 R ", page_obj);
        }
        append_formatted("] /Count %zu >>\nendobj\n", page_objects_.size());

        // Emit reserved Catalog object (ID 2)
        set_object_offset(CATALOG_OBJ_ID);
        append_formatted("%d 0 obj\n<< /Type /Catalog /Pages %d 0 R >>\nendobj\n",
                        CATALOG_OBJ_ID, PAGES_OBJ_ID);

        // Emit xref table in ascending object-ID order (0..N)
        xref_offset_ = current_offset();
        append_formatted("xref\n0 %zu\n0000000000 65535 f \n", object_offsets_.size() + 1);
        for (size_t offset : object_offsets_) {
            append_formatted("%010zu 00000 n \n", offset);
        }

        // Emit trailer
        append_formatted("trailer\n<< /Size %zu /Root %d 0 R >>\nstartxref\n%zu\n%%EOF\n",
                        object_offsets_.size() + 1, CATALOG_OBJ_ID, xref_offset_);
        finalized_ = true;
    }
};

// Factory function to create compressor based on type
inline std::unique_ptr<ImageCompressor> create_compressor(CompressionType type) {
    switch (type) {
        case CompressionType::Flate:
            return std::make_unique<FlateCompressor>();
        case CompressionType::JPEG:
            return std::make_unique<JPEGCompressor>();
        case CompressionType::None:
        default:
            return std::make_unique<NoCompressor>();
    }
}

// Utility function to get available compression methods
inline std::vector<CompressionType> get_available_compression_methods() {
    return {CompressionType::None, CompressionType::Flate, CompressionType::JPEG};
}

// Utility function to convert compression type to string
inline std::string compression_type_to_string(CompressionType type) {
    switch (type) {
        case CompressionType::None: return "none";
        case CompressionType::Flate: return "flate";
        case CompressionType::JPEG: return "jpeg";
        default: return "unknown";
    }
}

// Utility function to parse compression type from string
inline CompressionType compression_type_from_string(const std::string& str) {
    if (str == "none") return CompressionType::None;
    if (str == "flate") return CompressionType::Flate;
    if (str == "jpeg") return CompressionType::JPEG;
    throw PDFException("Unknown compression type: " + str);
}

} // namespace pdfimg
