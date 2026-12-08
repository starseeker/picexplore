#include "fsevents_watcher.h"
#include "../utils.h"

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <filesystem>

namespace fs = std::filesystem;

namespace {

struct FSEventsCallbackCtx {
    EventPublisher* publisher = nullptr;
    std::atomic<bool>* stop_requested = nullptr;
    bool recursive = true;
    std::string root_dir;
};

void fsevents_callback(ConstFSEventStreamRef,
                       void* client_info,
                       size_t num_events,
                       void* event_paths,
                       const FSEventStreamEventFlags*,
                       const FSEventStreamEventId*) {
    auto* ctx = static_cast<FSEventsCallbackCtx*>(client_info);
    if (!ctx || !ctx->publisher || (ctx->stop_requested && ctx->stop_requested->load())) return;
    char** paths = static_cast<char**>(event_paths);
    for (size_t i = 0; i < num_events; ++i) {
        if (!paths[i]) continue;
        std::string full = normalize_path(paths[i]);
        if (is_cache_or_db_path(full)) continue;
        if (!ctx->recursive && !ctx->root_dir.empty()) {
            const std::string parent = normalize_path(fs::path(full).parent_path().string());
            if (parent != ctx->root_dir && full != ctx->root_dir) continue;
        }
        ctx->publisher->enqueue(UpdateEvent::make_filesystem_changed(full));
    }
}

void release_ctx(const void* info) {
    delete static_cast<const FSEventsCallbackCtx*>(info);
}

} // namespace

FSEventsWatcher::~FSEventsWatcher() {
    stop();
}

void FSEventsWatcher::start(const std::string& directory,
                            moodycamel::ConcurrentQueue<UpdateEvent>& update_queue,
                            uint64_t session) {
    stop();
    stop_requested_ = false;
    root_dir_ = directory.empty() ? "" : normalize_path(directory);
    publisher_ = std::make_unique<EventPublisher>(update_queue, session, &stop_requested_);

    std::vector<std::string> dirs;
    if (!watch_dirs_.empty()) {
        dirs = watch_dirs_;
    } else if (!root_dir_.empty()) {
        dirs.push_back(root_dir_);
    }
    if (dirs.empty()) return;

    CFMutableArrayRef cf_paths = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
    if (!cf_paths) return;
    for (const auto& d : dirs) {
        CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, d.c_str(), kCFStringEncodingUTF8);
        if (s) {
            CFArrayAppendValue(cf_paths, s);
            CFRelease(s);
        }
    }

    auto* ctx = new FSEventsCallbackCtx{publisher_.get(), &stop_requested_, recursive_, root_dir_};
    FSEventStreamContext stream_ctx{0, ctx, nullptr, release_ctx, nullptr};

    FSEventStreamRef stream = FSEventStreamCreate(
        kCFAllocatorDefault,
        &fsevents_callback,
        &stream_ctx,
        cf_paths,
        kFSEventStreamEventIdSinceNow,
        0.25,
        kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer);
    CFRelease(cf_paths);

    if (!stream) {
        delete ctx;
        return;
    }

    dispatch_queue_t q = dispatch_queue_create("picexplore.fsevents", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(stream, q);
    if (!FSEventStreamStart(stream)) {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_release(q);
        return;
    }

    stream_ = stream;
    dispatch_q_ = q;
}

void FSEventsWatcher::stop() {
    stop_requested_ = true;
    if (stream_) {
        FSEventStreamRef stream = static_cast<FSEventStreamRef>(stream_);
        FSEventStreamStop(stream);
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        stream_ = nullptr;
    }
    if (dispatch_q_) {
        dispatch_queue_t q = static_cast<dispatch_queue_t>(dispatch_q_);
        dispatch_sync_f(q, nullptr, [](void*) {});
        dispatch_release(q);
        dispatch_q_ = nullptr;
    }
    publisher_.reset();
}
