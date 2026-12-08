#pragma once

#include "file_watcher.h"
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class Win32Watcher final : public FileWatcher {
public:
    Win32Watcher() = default;
    ~Win32Watcher() override;

    void set_recursive(bool recursive) override { recursive_ = recursive; }
    void set_watch_directories(const std::vector<std::string>& dirs) override { watch_dirs_ = dirs; }

    void start(const std::string& directory,
               moodycamel::ConcurrentQueue<UpdateEvent>& update_queue,
               uint64_t session = 0) override;
    void stop() override;

private:
    void watch_loop(std::vector<std::string> dirs);

    bool recursive_ = true;
    std::vector<std::string> watch_dirs_;
    std::unique_ptr<EventPublisher> publisher_;
    std::atomic<bool> stop_requested_{false};
    void* stop_event_ = nullptr; // HANDLE
    std::thread worker_;
};
