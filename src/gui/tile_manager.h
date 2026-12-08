#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "update_events.h"

class TileManager {
public:
    struct Tile {
        std::vector<uint8_t> rgb;
        int width = 0;
        int height = 0;
    };

    struct TileDiskCacheStats {
        size_t pyramid_count = 0;
        size_t file_count = 0;
        uint64_t total_bytes = 0;
    };

    TileManager(moodycamel::ConcurrentQueue<UpdateEvent>& queue, uint64_t session = 0);
    ~TileManager();

    void init(const std::string& cache_dir);
    void set_disk_cache_quota_bytes(uint64_t max_bytes);
    uint64_t disk_cache_quota_bytes() const;
    uint64_t clear_all_tiles();

    static TileDiskCacheStats inspect_disk_cache(const std::string& tiles_dir);
    static uint64_t enforce_disk_cache_quota(const std::string& tiles_dir,
                                             uint64_t max_bytes,
                                             const std::string& keep_hash = "");
    static uint64_t clear_disk_cache(const std::string& tiles_dir);
    void request_tiles(size_t image_id, const std::string& filepath, const std::string& hash,
                       uint64_t revision = 1, uint64_t request = 0);
    void cancel();

    bool are_tiles_ready(const std::string& hash) const;
    int max_zoom_level(const std::string& hash) const;

    // Cache lookup only. A miss schedules a bounded, deduplicated disk read.
    std::shared_ptr<const Tile> get_tile(const std::string& hash, int tx, int ty, int zoom_level);

    // Memory-cache-only lookup (never schedules disk I/O); used for coarser LOD fallbacks.
    std::shared_ptr<const Tile> get_cached_tile_only(const std::string& hash, int tx, int ty, int zoom_level);

    size_t max_cached_tiles() const { return max_cache_bytes_ / (size_t(TILE_SIZE) * TILE_SIZE * 3); }

    static constexpr int TILE_SIZE = 512;
    static constexpr int MAX_PYRAMID_LEVELS = 8; // z0..z7 (up to 1/128 scale)
    static constexpr int CACHE_FORMAT_VERSION = 3;

    // Compute exact dimensions of pyramid level L using ceiling-halving.
    static int level_dim(int orig_dim, int level) {
        int d = orig_dim;
        for (int i = 0; i < level && d > 1; ++i) d = (d + 1) / 2;
        return std::max(1, d);
    }

    static int compute_max_level(int orig_w, int orig_h) {
        int lvl = 0;
        int w = orig_w, h = orig_h;
        while (lvl + 1 < MAX_PYRAMID_LEVELS && (w > TILE_SIZE || h > TILE_SIZE)) {
            w = (w + 1) / 2;
            h = (h + 1) / 2;
            ++lvl;
        }
        return lvl;
    }

private:
    friend struct TileTestAccess;
    struct Request {
        JobToken token;
        std::string path;
        std::string hash;
        uint64_t sequence = 0;
    };
    struct Read {
        Request request;
        std::string key;
        std::string path;
    };
    struct Cached {
        std::string key;
        std::shared_ptr<const Tile> tile;
    };
    struct ReadyInfo {
        int orig_w = 0;
        int orig_h = 0;
        int max_level = 0;
    };

    void generate_worker();
    void read_worker();
    bool generate_tiles(const Request& request, const ImageProbe& probe, int& out_max_level);
    bool current(const Request& request) const;
    void fail(const Request& request, const std::string& message);

    EventPublisher publisher_;
    std::string cache_dir_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> sequence_{0};
    std::thread generator_;
    std::vector<std::thread> readers_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    Request active_;
    bool pending_ = false;
    std::deque<Read> reads_;
    std::unordered_set<std::string> pending_reads_, failed_reads_;
    std::unordered_map<std::string, ReadyInfo> ready_;
    std::list<Cached> cache_;
    std::unordered_map<std::string, std::list<Cached>::iterator> cache_map_;
    size_t cache_bytes_ = 0;
    size_t max_cache_bytes_ = 384ULL * 1024 * 1024;
    size_t max_pending_reads_ = 1024;
    std::atomic<uint64_t> disk_cache_quota_bytes_{4096ULL * 1024 * 1024};
};
