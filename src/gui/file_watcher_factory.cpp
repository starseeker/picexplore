#include "file_watcher.h"

#if defined(__linux__)
#include "inotify_watcher.h"
#elif defined(__APPLE__)
#include "fsevents_watcher.h"
#elif defined(_WIN32)
#include "win32_watcher.h"
#endif

namespace {

// Fallback watcher for platforms without a native watcher backend yet.
// ScanCoordinator's periodic reconciliation continues to detect filesystem changes.
class NullFileWatcher final : public FileWatcher {
public:
    void start(const std::string&, moodycamel::ConcurrentQueue<UpdateEvent>&, uint64_t) override {}
    void stop() override {}
};

} // namespace

std::unique_ptr<FileWatcher> create_platform_file_watcher() {
#if defined(__linux__)
    return std::make_unique<InotifyWatcher>();
#elif defined(__APPLE__)
    return std::make_unique<FSEventsWatcher>();
#elif defined(_WIN32)
    return std::make_unique<Win32Watcher>();
#else
    return std::make_unique<NullFileWatcher>();
#endif
}
