#pragma once

#include "file_watcher.h"
#include <atomic>
#include <memory>
#include <string>
#include <vector>

class FSEventsWatcher final : public FileWatcher {
public:
    FSEventsWatcher() = default;
    ~FSEventsWatcher() override;

    void set_recursive(bool recursive) override { recursive_ = recursive; }
    void set_watch_directories(const std::vector<std::string>& dirs) override { watch_dirs_ = dirs; }

    void start(const std::string& directory,
               moodycamel::ConcurrentQueue<UpdateEvent>& update_queue,
               uint64_t session = 0) override;
    void stop() override;

private:
    bool recursive_ = true;
    std::vector<std::string> watch_dirs_;
    std::string root_dir_;
    std::unique_ptr<EventPublisher> publisher_;
    std::atomic<bool> stop_requested_{false};
    void* stream_ = nullptr;   // FSEventStreamRef
    void* dispatch_q_ = nullptr; // dispatch_queue_t
};
