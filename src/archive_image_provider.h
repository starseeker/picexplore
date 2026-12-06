#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct ArchiveImageDescriptor {
    std::string member_path;       // Sanitized relative path inside container (forward slashes, no leading slash)
    uint64_t compressed_size = 0;  // Compressed byte length if known
    uint64_t uncompressed_size = 0;// Uncompressed byte length if known
    int width = 0;                 // Optional probed width (0 = probe on demand)
    int height = 0;                // Optional probed height (0 = probe on demand)
    std::string ext;               // Lowercase image extension (e.g. "jpg", "png", "webp", "tif")
};

// Abstract provider for enumerating and extracting raster images embedded in
// ZIP-based Office documents (.odt/.odp/.ods/.odg/.docx/.pptx/.xlsx/.epub)
// and archive containers (.zip/.cbz/.tar/.tar.gz/.tgz/.tar.bz2/.tar.xz/.tar.zst/.7z/.cbt).
//
// Default implementation combines:
//  1. A built-in MIT random-access ZIP/ZIP64 reader over zlib (O(1) seek per member).
//  2. An optional BSD-2-Clause libarchive backend with single-pass bounded caching
//     for sequential archives (.tar.gz, .tar.xz, .7z, etc.).
class ArchiveImageProvider {
public:
    virtual ~ArchiveImageProvider() = default;

    // Enumerate raster image entries inside a ZIP/Office/archive container.
    // For ZIP/Office containers this reads only the central directory (< 1 ms).
    // For sequential archives (.tar.gz, .7z) this performs a single streaming pass
    // and populates a bounded extraction cache so subsequent thumbnails don't re-decompress.
    virtual bool list_images(const std::string& container_path,
                             std::vector<ArchiveImageDescriptor>& out_images,
                             const std::atomic<bool>* cancelled = nullptr,
                             std::string* error_out = nullptr) const = 0;

    // Extract raw image file bytes for a specific member inside the container.
    virtual bool extract_member(const std::string& container_path,
                                const std::string& member_path,
                                std::vector<uint8_t>& out_bytes,
                                const std::atomic<bool>* cancelled = nullptr) const = 0;

    // Return a readable file path on disk containing the member's raw bytes
    // (reusing the sequential archive cache when available, or extracting into
    // a bounded cache file for large streaming operations like TileManager).
    virtual bool materialize_member_file(const std::string& container_path,
                                         const std::string& member_path,
                                         std::string& out_disk_path,
                                         const std::atomic<bool>* cancelled = nullptr) const = 0;
};

// Returns the process-wide default ArchiveImageProvider instance (thread-safe).
const ArchiveImageProvider& default_archive_image_provider();
