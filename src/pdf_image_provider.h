#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct PdfImageDescriptor {
    int page = 0;            // 1-based page number of first occurrence
    int obj_num = 0;         // PDF indirect object number (>0) or negative mosaic ID (<0)
    int width = 0;
    int height = 0;
    int bits_per_component = 8;
    uint64_t encoded_size = 0; // Compressed stream byte length inside PDF
    std::string filter;      // Primary codec filter (e.g. "DCTDecode", "FlateDecode", "CCITTFaxDecode", "JPXDecode", "Mosaic")
    std::string colorspace;  // e.g. "DeviceRGB", "DeviceGray", "DeviceCMYK", "Indexed", "ICCBased"
    std::string ext;         // Preferred virtual extension ("jpg", "jp2", "png")
    bool has_smask = false;
};

// Negative obj_num encodes a reassembled PDF strip/tile mosaic for a 1-based page and 0-based group.
inline constexpr bool is_pdf_mosaic_id(int obj_num) { return obj_num < 0; }
inline constexpr int make_pdf_mosaic_id(int page, int group_idx) {
    return -(((page > 0 ? page : 1) << 6) | (group_idx & 63));
}
inline constexpr int pdf_mosaic_page(int obj_num) { return (-obj_num) >> 6; }
inline constexpr int pdf_mosaic_group(int obj_num) { return (-obj_num) & 63; }

struct PdfDecodedImage {
    std::vector<uint8_t> rgb;
    int width = 0;
    int height = 0;
    int orig_width = 0;
    int orig_height = 0;
    std::string error;
    explicit operator bool() const { return !rgb.empty() && width > 0 && height > 0 && error.empty(); }
};

struct PdfExtractedImage {
    std::vector<uint8_t> bytes; // Native compressed bytes (JPEG/JP2) or PNG-encoded bytes
    std::string ext;            // "jpg", "jp2", or "png"
    bool is_native = false;     // true if lossless raw stream (DCTDecode/JPXDecode)
    int width = 0;
    int height = 0;
    std::string error;
    explicit operator bool() const { return !bytes.empty() && error.empty(); }
};

// Abstract provider for enumerating and decoding raster images embedded in PDFs.
// The default implementation is PicExplore's built-in MIT C++17 PDF XObject reader
// (using zlib, libjpeg-turbo, libtiff for CCITT G3/G4, and optional BSD libopenjp2).
// Alternative permissive backends (e.g. Apache-2.0 PDFium or libqpdf) can plug in here.
class PdfImageProvider {
public:
    static constexpr int DEFAULT_MIN_DIM = 64;

    virtual ~PdfImageProvider() = default;

    // Fast metadata-only enumeration of embedded raster images in a PDF.
    // Does not decompress pixel streams. Filters out /ImageMask, /SMask,
    // repeated XObject object numbers, and tiny artifacts below min_dim.
    virtual bool list_images(const std::string& pdf_path,
                             std::vector<PdfImageDescriptor>& out_images,
                             int min_dim = DEFAULT_MIN_DIM,
                             std::string* error_out = nullptr,
                             const std::atomic<bool>* cancelled = nullptr) const = 0;

    // Look up metadata for a single image object inside a PDF.
    virtual bool probe_image(const std::string& pdf_path,
                             int obj_num,
                             PdfImageDescriptor& out_desc) const = 0;

    // Decode a specific embedded image object to 8-bit RGB, optionally downscaling
    // toward target_w x target_h (0, 0 = full native resolution).
    virtual PdfDecodedImage decode_image(const std::string& pdf_path,
                                         int obj_num,
                                         int target_w = 0,
                                         int target_h = 0,
                                         const std::atomic<bool>* cancelled = nullptr) const = 0;

    // Extract native encoded bytes (JPEG for DCTDecode, JP2 for JPXDecode) or
    // PNG-encoded RGB bytes for saving/external editing/content hashing.
    virtual PdfExtractedImage extract_image(const std::string& pdf_path,
                                            int obj_num,
                                            const std::atomic<bool>* cancelled = nullptr) const = 0;

    // Compute a content hash for an embedded image. For native JPEG/JP2 streams,
    // hashes the exact embedded compressed bytes so standalone copies match!
    virtual bool compute_image_hash(const std::string& pdf_path,
                                    int obj_num,
                                    std::string& hash_out,
                                    const std::atomic<bool>* cancelled = nullptr) const = 0;

    // Stream full-resolution 8-bit RGB scanlines (y = 0..height-1) with O(width) memory
    // for deep-zoom tile pyramid generation. Returns false if unsupported, failed, or cancelled.
    virtual bool stream_image_rows(const std::string& pdf_path,
                                   int obj_num,
                                   int& out_width,
                                   int& out_height,
                                   const std::function<bool(int y, const uint8_t* rgb_row)>& row_cb,
                                   const std::atomic<bool>* cancelled = nullptr) const = 0;

    // Returns true if stream_image_rows() can stream this image with bounded memory.
    static bool supports_streaming(const PdfImageDescriptor& desc) {
        if (desc.has_smask || desc.width <= 0 || desc.height <= 0) return false;
        return desc.filter == "DCTDecode" || desc.filter == "DCT" ||
               desc.filter == "CCITTFaxDecode" || desc.filter == "CCF" ||
               desc.filter == "FlateDecode" || desc.filter == "Fl" ||
#ifdef PICEXPLORE_HAVE_JBIG2
               desc.filter == "JBIG2Decode" ||
#endif
#ifdef PICEXPLORE_HAVE_OPENJPEG
               desc.filter == "JPXDecode" ||
#endif
               desc.filter == "Mosaic" ||
               desc.filter == "Raw";
    }
};

// Returns the process-wide default PdfImageProvider instance (thread-safe).
const PdfImageProvider& default_pdf_image_provider();
