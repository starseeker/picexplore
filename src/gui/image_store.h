#pragma once

#include <string>
#include <vector>
#include <array>
#include <atomic>
#include <functional>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "update_events.h"
#include "../utils.h"

struct ImageEntry {
    // Identity
    std::string filepath;
    std::string content_hash;
    // Stable catalog identity; never a position in the display order.
    size_t index = static_cast<size_t>(-1);
    uint64_t revision = 1;
    FileStamp file_stamp;

    // Metadata
    int original_width = 0;
    int original_height = 0;
    double aspect_ratio = 1.0;
    bool metadata_known = false;
    uintmax_t file_size = 0;
    uintmax_t file_timestamp = 0;
    int64_t exif_timestamp = 0;
    int duplicate_count = 1;

    // SIFT Visual Similarity
    std::array<float, 64> sift_global_vector{};
    bool sift_vector_loaded = false;
    double similarity_score = 0.0;

    // Highest quality we have available
    ThumbQuality best_quality = ThumbQuality::NONE;
    
    // Request tracking to prevent queue spam
    uint64_t last_requested_generation = 0;
    uint64_t last_fulfilled_generation = 0;

    // Decoded RGB cache
    struct DecodedThumb {
        std::vector<uint8_t> rgb_data;
        int width = 0;
        int height = 0;
        ThumbQuality quality = ThumbQuality::NONE;
    };
    DecodedThumb decoded;
    DecodedThumb square_thumb;

    // Pre-scaled image for current layout dimensions
    struct ScaledImage {
        std::vector<uint8_t> rgb_data;
        int width = 0;
        int height = 0;
        int layout_width = 0;
        int layout_height = 0;
        ThumbQuality quality = ThumbQuality::NONE;
    };
    ScaledImage scaled;
};

struct ImageFilter {
    std::string query;           // Whitespace-separated case-insensitive substrings matched against filepath
    std::string format_category; // Empty = all, or canonical category: JPG, PNG, WEBP, TIFF, PDF, DJVU, JP2, AVIF, JXL, HEIC, GIF, PSD, BMP, RAW, SVG
    bool duplicates_only = false;
    bool errors_only = false;

    bool empty() const {
        return query.empty() && format_category.empty() && !duplicates_only && !errors_only;
    }
};

class DatabaseManager;

class ImageStore {
public:
    ImageStore();
    ~ImageStore();
    ImageStore(const ImageStore&) = delete;
    ImageStore& operator=(const ImageStore&) = delete;
    ImageStore(ImageStore&&) = default;
    ImageStore& operator=(ImageStore&&) = default;

    bool contains(size_t id) const { return entries_.count(id) != 0; }
    const std::vector<size_t>& order() const { return order_; }
    ImageEntry& at_position(size_t position) { return get(order_.at(position)); }
    const ImageEntry& at_position(size_t position) const { return get(order_.at(position)); }

    // Clear all entries and caches
    void clear();

    // Add a new image (from scan discovery or LMDB load)
    size_t add_image(std::string filepath, double aspect_ratio,
                     int width = 0, int height = 0,
                     uintmax_t file_size = 0, uintmax_t file_timestamp = 0,
                     std::string hash = "", FileStamp stamp = {},
                     int64_t exif_timestamp = 0);

    // Remove an image (e.g. from file deletion)
    void remove_image(std::string filepath);

    // Rename an image (e.g. from file rename)
    void rename_image(std::string old_filepath, std::string new_filepath);

    void set_thumbnail(size_t index, const std::string& filepath, ThumbQuality quality,
                       const uint8_t* jpeg_data, size_t jpeg_size,
                       int width, int height);

    void set_thumbnail_rgb(size_t index, const std::string& filepath, ThumbQuality quality,
                           std::vector<uint8_t>&& rgb_data, int width, int height, uint64_t generation);

    // Update an entry's content hash and maintain the O(1) hash index.
    void set_content_hash(size_t index, const std::string& hash);

    // O(1) lookup of all in-memory filepaths sharing a non-empty content hash.
    std::vector<std::string> get_filepaths_for_hash(const std::string& hash,
                                                    const std::string& exclude_filepath = "") const;

    // Access
    ImageEntry& get(size_t index);
    const ImageEntry& get(size_t index) const;
    const uint8_t* get_scaled_image(size_t index, int target_w, int target_h);
    size_t count() const;
    size_t size() const { return count(); }

    // Aspect ratio list for layout engine
    std::vector<double> get_aspect_ratios() const;

    // Filtered aspect ratios for layout engine.
    // Returns {image_id, aspect_ratio} pairs by value (thread-safe on const snapshots).
    // If dir is empty, returns all images. If deduplicate is true, keeps the first
    // representative per unique non-empty content_hash in current sort order.
    std::vector<std::pair<size_t,double>> get_filtered_aspects(const std::string& dir,
                                                               bool deduplicate = false,
                                                               const ImageFilter* filter = nullptr) const;

    enum class SortCriteria {
        ALPHABETICAL,
        FILE_SIZE,
        TIMESTAMP,
        EXIF_DATE,
        PIXEL_AREA,
        ASPECT_RATIO,
        DUPLICATE_COUNT,
        SIMILARITY_FAST,
        SIMILARITY_ACCURATE
    };
    void sort_entries(SortCriteria criteria, bool ascending);
    bool sort_by_similarity(size_t query_index, bool high_accuracy, DatabaseManager* db = nullptr,
                            std::atomic<size_t>* progress_counter = nullptr,
                            int preferred_size = 512,
                            std::atomic<bool>* stop_requested = nullptr);
    void ensure_duplicate_counts();
    size_t find_by_filepath(const std::string& filepath) const;

    // Detached metadata snapshots are safe inputs for background analysis/export.
    ImageStore snapshot() const;
    ImageStore snapshot_subset(const std::vector<size_t>& ids) const;
    bool apply_similarity(const ImageStore& result, size_t query_id);

    // Memory management: Evict unused RGB and scaled data
    void evict_memory_if_needed();
    void mark_visible(const std::vector<size_t>& visible_indices);

private:
    friend struct CatalogTestAccess;
    std::unordered_map<size_t, ImageEntry> entries_;
    std::vector<size_t> order_;
    size_t next_id_ = 0;
    std::unordered_map<std::string, size_t> path_to_index_;
    std::unordered_map<std::string, std::unordered_set<size_t>> hash_to_ids_;

    // To manage memory budget, we track LRU of DecodedThumb and ScaledImage
    std::unordered_set<size_t> currently_visible_set_;
    
    // Configurable memory budgets (in bytes)
    size_t decoded_rgb_memory_used_ = 0;
    size_t scaled_rgb_memory_used_ = 0;

    size_t MAX_DECODED_MEMORY = 512 * 1024 * 1024; // 512MB
    size_t MAX_SCALED_MEMORY = 256 * 1024 * 1024;  // 256MB

    std::list<size_t> lru_list_;
    std::unordered_map<size_t, std::list<size_t>::iterator> lru_map_;

    void update_lru(size_t index);
    bool decode_jpeg(const uint8_t* jpeg_data, size_t jpeg_size, std::vector<uint8_t>& rgb_data, int& width, int& height);
};
