#pragma once

#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <string>
#include <map>
#include <deque>
#include <unordered_set>
#include "../third_party/concurrentqueue/concurrentqueue.h"
#include "update_events.h"
#include "../database.h"

struct ThumbRequest {
    size_t image_index;
    std::string filepath;
    ThumbQuality target_quality;
    std::string hash;
    uint64_t generation;
    int layout_w;
    int layout_h;
    JobToken token;
};

class ThumbnailPipeline {
public:
    ThumbnailPipeline(moodycamel::ConcurrentQueue<UpdateEvent>& update_queue,
                      const std::string& db_path = "", uint64_t session = 0);
    ~ThumbnailPipeline();

    void start(int num_workers = 4);
    void stop();

    bool request_thumbnail(size_t image_index, const std::string& filepath, const std::string& hash, ThumbQuality quality, bool urgent, uint64_t generation = 0, int layout_w = 0, int layout_h = 0, uint64_t revision = 1);
    
    bool decode_jpeg(const uint8_t* data, size_t size, std::vector<uint8_t>& rgb_data, int& width, int& height);

    void set_generation(uint64_t gen);
    uint64_t get_generation() const;

private:
    EventPublisher update_queue_;
    std::string db_path_;
    
    DatabaseManager db_;

    std::vector<std::thread> workers_;
    std::atomic<bool> stop_requested_;

    // One latest request per image and priority class, bounded across the session.
    std::map<std::pair<size_t, bool>, ThumbRequest> requests_;
    std::unordered_set<size_t> in_flight_;
    static constexpr size_t MAX_REQUESTS = 512;
    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;
    std::atomic<uint64_t> current_generation_{0};
    std::string last_dispatched_path_;
    std::atomic<bool> rotational_mode_{false};

    // Batched LMDB writer thread: coalesces thumbnail writes so workers never block
    // on per-thumbnail fsyncs while keeping LMDB commits ACID-durable.
    struct PendingDbWrite {
        std::string filepath;
        std::string hash;
        FileStamp stamp;
        std::string tier;
        std::vector<uint8_t> jpeg;
        std::vector<uint8_t> sq128_jpeg;
        ImageMetadata meta{};
        bool has_meta = false;
    };
    std::thread db_writer_;
    std::mutex db_write_mutex_;
    std::condition_variable db_write_cv_;
    std::deque<PendingDbWrite> pending_writes_;
    bool db_writer_stop_ = false;
    static constexpr size_t MAX_PENDING_WRITES = 256;

    void enqueue_db_write(PendingDbWrite&& item);
    void db_writer_thread();
    void worker_thread();
    bool process_request(const ThumbRequest& req, bool is_upgrade = false);
};
