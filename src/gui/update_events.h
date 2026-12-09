#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include "../utils.h"
#include "../work_budget.h"
#include "../third_party/concurrentqueue/concurrentqueue.h"

// Thumbnail quality levels
enum class ThumbQuality {
    FAILED = -1,   // Failed to generate
    NONE = 0,      // Grey rectangle only
    TINY = 32,     // 32px thumbnail
    SMALL = 64,    // 64px thumbnail
    MEDIUM = 128,  // 128px thumbnail
    LARGE = 256,   // 256px thumbnail
    XLARGE = 512,  // 512px thumbnail
    XXLARGE = 1024,// 1024px thumbnail
    FULL = 2048,   // 2048px thumbnail
    SQUARE_64 = 6400,   // 64x64 square crop thumbnail
    SQUARE_128 = 12800  // 128x128 square crop thumbnail
};

inline bool is_square_quality(ThumbQuality q) {
    return q == ThumbQuality::SQUARE_64 || q == ThumbQuality::SQUARE_128;
}

inline ThumbQuality canonical_thumb_quality(int max_dim) {
    if (max_dim <= 32) return ThumbQuality::TINY;
    if (max_dim <= 64) return ThumbQuality::SMALL;
    if (max_dim <= 128) return ThumbQuality::MEDIUM;
    if (max_dim <= 256) return ThumbQuality::LARGE;
    if (max_dim <= 512) return ThumbQuality::XLARGE;
    if (max_dim <= 1024) return ThumbQuality::XXLARGE;
    return ThumbQuality::FULL;
}

// Identity of the catalog version a background job was allowed to read.
struct JobToken {
    uint64_t session = 0;
    size_t image_id = static_cast<size_t>(-1);
    uint64_t revision = 0;
    uint64_t request = 0;
    bool has_image() const { return image_id != static_cast<size_t>(-1); }
};

struct UpdateEvent {
    std::shared_ptr<ByteBudget::Lease> queue_reservation;
    uint64_t session = 0;
    JobToken job;
    enum class Type {
        IMAGE_DISCOVERED,
        IMAGE_DELETED,
        IMAGE_RENAMED,
        THUMB_READY,
        THUMB_RGB_READY,
        THUMB_GENERATION_PROGRESS,
        THUMB_FAILED,
        FULL_RES_READY,
        FULL_RES_FAILED,
        JOB_CANCELLED,
        TILES_READY,
        TILE_AVAILABLE,
        SCAN_PROGRESS,
        SCAN_COMPLETE,
        TILE_GENERATION_PROGRESS,
        GC_PROGRESS,
        GC_COMPLETE,
        DATABASE_ERROR,
        SCAN_ERROR,
        FILESYSTEM_CHANGED,
        FILESYSTEM_RENAMED,
        WATCH_STATUS
    };

    Type type;
    std::string message;

    // Payload for GC_PROGRESS / GC_COMPLETE
    struct {
        int checked;
        int total;
        int pruned;
    } gc;

    // Payload for IMAGE_DISCOVERED
    struct {
        std::string filepath;
        std::string content_hash;
        FileStamp stamp;
        int width;
        int height;
        double aspect_ratio;
        uintmax_t file_size;
        uintmax_t file_timestamp;
        int64_t exif_timestamp;
        ThumbQuality best_quality;
        std::vector<uint8_t> jpeg_data;
        int thumb_width;
        int thumb_height;
    } image;

    // Payload for THUMB_READY
    struct {
        size_t image_index;
        std::string filepath;
        ThumbQuality quality;
        std::vector<uint8_t> jpeg_data;
        int width;
        int height;
    } thumb;

    // Payload for THUMB_RGB_READY
    struct {
        size_t image_index;
        std::string filepath;
        std::string content_hash;
        ThumbQuality quality;
        std::vector<uint8_t> rgb_data;
        int width;
        int height;
        int orig_width;
        int orig_height;
        int64_t exif_timestamp;
        uint64_t generation;
    } thumb_rgb;

    // Payload for FULL_RES_READY
    struct {
        size_t image_index;
        std::string filepath;
        std::vector<uint8_t> rgb_data;
        std::vector<std::vector<uint8_t>> anim_frames;
        std::vector<int> anim_delays_ms;
        int width;
        int height;
    } full_res;

    // Payload for THUMB_GENERATION_PROGRESS
    struct {
        size_t image_index;
        std::string filepath;
        int percent;
    } thumb_progress;

    // Payload for SCAN_PROGRESS
    struct {
        int found;
    } progress;

    // Payload for SCAN_COMPLETE
    struct {
        bool changed;
    } scan_complete;

    // Payload for IMAGE_DELETED
    struct {
        std::string filepath;
    } deletion;

    // Payload for IMAGE_RENAMED
    struct {
        std::string old_filepath;
        std::string new_filepath;
    } rename;

    // Payload for THUMB_FAILED
    struct {
        size_t image_index;
        std::string filepath;
        ThumbQuality target_quality;
    } failed;

    // Payload for TILE_GENERATION_PROGRESS
    struct {
        size_t image_index;
        std::string filepath;
        int current_row;
        int total_rows;
    } tile_progress;

    static UpdateEvent make_message(Type type, const std::string& message) {
        UpdateEvent event{};
        event.type = type;
        event.message = message;
        return event;
    }

    // Helper constructors
    static UpdateEvent make_gc_progress(int checked, int total, int pruned) {
        UpdateEvent ev{};
        ev.type = Type::GC_PROGRESS;
        ev.gc.checked = checked;
        ev.gc.total = total;
        ev.gc.pruned = pruned;
        return ev;
    }

    static UpdateEvent make_gc_complete(int checked, int total, int pruned) {
        UpdateEvent ev{};
        ev.type = Type::GC_COMPLETE;
        ev.gc.checked = checked;
        ev.gc.total = total;
        ev.gc.pruned = pruned;
        return ev;
    }

    static UpdateEvent make_tile_progress(size_t index, const std::string& filepath, int current, int total) {
        UpdateEvent ev{};
        ev.type = Type::TILE_GENERATION_PROGRESS;
        ev.tile_progress.image_index = index;
        ev.tile_progress.filepath = filepath;
        ev.tile_progress.current_row = current;
        ev.tile_progress.total_rows = total;
        return ev;
    }

    static UpdateEvent make_image_discovered(
        const std::string& path, const std::string& hash,
        int w, int h, double ar, uintmax_t fsize = 0, uintmax_t ftime = 0,
        ThumbQuality bq = ThumbQuality::NONE, const std::vector<uint8_t>& jpeg_data = {},
        int thumb_w = 0, int thumb_h = 0) {
        UpdateEvent ev{};
        ev.type = Type::IMAGE_DISCOVERED;
        ev.image.filepath = path;
        ev.image.content_hash = hash;
        ev.image.width = w;
        ev.image.height = h;
        ev.image.aspect_ratio = ar;
        ev.image.file_size = fsize;
        ev.image.file_timestamp = ftime;
        ev.image.best_quality = bq;
        ev.image.jpeg_data = jpeg_data;
        ev.image.thumb_width = thumb_w;
        ev.image.thumb_height = thumb_h;
        return ev;
    }

    static UpdateEvent make_thumb_failed(size_t index, const std::string& filepath, ThumbQuality q) {
        UpdateEvent ev{};
        ev.type = Type::THUMB_FAILED;
        ev.failed.image_index = index;
        ev.failed.filepath = filepath;
        ev.failed.target_quality = q;
        return ev;
    }

    static UpdateEvent make_thumb_ready(
        size_t index, const std::string& filepath, ThumbQuality q,
        const std::vector<uint8_t>& jpeg_data, int w, int h) {
        UpdateEvent ev{};
        ev.type = Type::THUMB_READY;
        ev.thumb.image_index = index;
        ev.thumb.filepath = filepath;
        ev.thumb.quality = q;
        ev.thumb.jpeg_data = jpeg_data;
        ev.thumb.width = w;
        ev.thumb.height = h;
        return ev;
    }

    static UpdateEvent make_thumb_generation_progress(size_t index, const std::string& filepath, int percent) {
        UpdateEvent ev{};
        ev.type = Type::THUMB_GENERATION_PROGRESS;
        ev.thumb_progress.image_index = index;
        ev.thumb_progress.filepath = filepath;
        ev.thumb_progress.percent = percent;
        return ev;
    }

    static UpdateEvent make_thumb_rgb_ready(
        size_t index, const std::string& filepath, const std::string& hash,
        ThumbQuality q, const std::vector<uint8_t>& rgb, int w, int h, uint64_t generation,
        int orig_w = 0, int orig_h = 0, int64_t exif_ts = 0) {
        UpdateEvent ev{};
        ev.type = Type::THUMB_RGB_READY;
        ev.thumb_rgb.image_index = index;
        ev.thumb_rgb.filepath = filepath;
        ev.thumb_rgb.content_hash = hash;
        ev.thumb_rgb.quality = q;
        ev.thumb_rgb.rgb_data = rgb;
        ev.thumb_rgb.width = w;
        ev.thumb_rgb.height = h;
        ev.thumb_rgb.orig_width = orig_w;
        ev.thumb_rgb.orig_height = orig_h;
        ev.thumb_rgb.exif_timestamp = exif_ts;
        ev.thumb_rgb.generation = generation;
        return ev;
    }

    static UpdateEvent make_thumb_rgb_ready(
        size_t index, const std::string& filepath, const std::string& hash,
        ThumbQuality q, std::vector<uint8_t>&& rgb, int w, int h, uint64_t generation) {
        UpdateEvent ev{};
        ev.type = Type::THUMB_RGB_READY;
        ev.thumb_rgb.image_index = index;
        ev.thumb_rgb.filepath = filepath;
        ev.thumb_rgb.content_hash = hash;
        ev.thumb_rgb.quality = q;
        ev.thumb_rgb.rgb_data = std::move(rgb);
        ev.thumb_rgb.width = w;
        ev.thumb_rgb.height = h;
        ev.thumb_rgb.generation = generation;
        return ev;
    }

    static UpdateEvent make_full_res_ready(
        size_t index, const std::string& filepath,
        std::vector<uint8_t> rgb, int w, int h) {
        UpdateEvent ev{};
        ev.type = Type::FULL_RES_READY;
        ev.full_res.image_index = index;
        ev.full_res.filepath = filepath;
        ev.full_res.rgb_data = std::move(rgb);
        ev.full_res.width = w;
        ev.full_res.height = h;
        return ev;
    }

    static UpdateEvent make_scan_progress(int found) {
        UpdateEvent e{};
        e.type = Type::SCAN_PROGRESS;
        e.progress.found = found;
        return e;
    }

    static UpdateEvent make_scan_complete(bool changed = true) {
        UpdateEvent e{};
        e.type = Type::SCAN_COMPLETE;
        e.scan_complete.changed = changed;
        return e;
    }

    static UpdateEvent make_image_deleted(const std::string& path) {
        UpdateEvent e{};
        e.type = Type::IMAGE_DELETED;
        e.deletion.filepath = path;
        return e;
    }

    static UpdateEvent make_image_renamed(const std::string& old_path, const std::string& new_path) {
        UpdateEvent e{};
        e.type = Type::IMAGE_RENAMED;
        e.rename.old_filepath = old_path;
        e.rename.new_filepath = new_path;
        return e;
    }

    static UpdateEvent make_filesystem_changed(const std::string& path = "") {
        return make_message(Type::FILESYSTEM_CHANGED, path);
    }

    static UpdateEvent make_filesystem_renamed(const std::string& old_path, const std::string& new_path) {
        UpdateEvent e{};
        e.type = Type::FILESYSTEM_RENAMED;
        e.rename.old_filepath = old_path;
        e.rename.new_filepath = new_path;
        return e;
    }
};

// Each producer keeps its session even after the UI opens another directory.
class EventPublisher {
public:
    EventPublisher() = default;
    EventPublisher(moodycamel::ConcurrentQueue<UpdateEvent>& queue, uint64_t session = 0,
                   const std::atomic<bool>* stop = nullptr)
        : queue_(&queue), session_(session), stop_(stop) {}
    uint64_t session() const { return session_; }
    void enqueue(UpdateEvent event, JobToken job = {}) const {
        event.session = session_;
        event.job = job;
        event.job.session = session_;
        const size_t bytes = 128 * 1024 + event.thumb_rgb.rgb_data.size() + event.full_res.rgb_data.size() +
            event.thumb.jpeg_data.size() + event.image.jpeg_data.size();
        event.queue_reservation = ByteBudget::events().acquire(bytes, stop_);
        if (event.queue_reservation) queue_->enqueue(std::move(event));
    }
private:
    moodycamel::ConcurrentQueue<UpdateEvent>* queue_ = nullptr;
    uint64_t session_ = 0;
    const std::atomic<bool>* stop_ = nullptr;
};
