#pragma once

#include <memory>
#include <string>
#include <vector>
#include "update_events.h"
#include "../third_party/concurrentqueue/concurrentqueue.h"

class FileWatcher {
public:
    virtual ~FileWatcher() = default;

    // Configure recursive traversal vs explicit directory watch list before start().
    virtual void set_recursive(bool recursive) {}
    virtual void set_watch_directories(const std::vector<std::string>& dirs) {}

    // Start watching the specified directory
    virtual void start(const std::string& directory, moodycamel::ConcurrentQueue<UpdateEvent>& update_queue, uint64_t session = 0) = 0;

    // Stop watching
    virtual void stop() = 0;
};

// Creates the native FileWatcher implementation for the current platform
// (InotifyWatcher on Linux; graceful fallback on platforms awaiting native backends).
std::unique_ptr<FileWatcher> create_platform_file_watcher();
