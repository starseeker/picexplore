#include "inotify_watcher.h"
#include "platform.h"
#include "utils.h"
#include <unistd.h>
#include <poll.h>
#include <dirent.h>
#include <sys/stat.h>
#include <filesystem>
#include <cstring>
#include <cerrno>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

InotifyWatcher::~InotifyWatcher() { stop(); }

void InotifyWatcher::start(const std::string& directory, moodycamel::ConcurrentQueue<UpdateEvent>& queue, uint64_t session) {
    if (watch_thread_.joinable()) return;
    directory_ = normalize_path(directory);
    update_queue_ = EventPublisher(queue, session, &stop_requested_);
    stop_requested_ = false;
    degraded_ = false;
    transient_degraded_ = false;
    rebuild_ = false;
    inotify_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd_ == -1) {
        degraded("Could not initialize file watching", true);
        return;
    }
    watch_thread_ = std::thread(&InotifyWatcher::watch_thread_func, this);
}

void InotifyWatcher::stop() {
    stop_requested_ = true;
    if (watch_thread_.joinable()) watch_thread_.join();
    if (inotify_fd_ != -1) close(inotify_fd_);
    inotify_fd_ = -1;
    wd_to_path_.clear();
    pending_renames_.clear();
}

void InotifyWatcher::changed() { changed_ = true; }

void InotifyWatcher::degraded(const std::string& reason, bool transient) {
    if (!degraded_) {
        update_queue_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::WATCH_STATUS,
            reason + ". Periodic scans remain active; File > Rescan retries now."));
    }
    degraded_ = true;
    if (transient) transient_degraded_ = true;
    changed();
}

void InotifyWatcher::add_watch_recursive(const std::string& root_path) {
    if (stop_requested_ || is_cache_or_db_path(root_path)) return;

    auto add = [this](const std::string& dir) -> bool {
        if (wd_to_path_.size() >= 16384) {
            // Watch limit is a permanent OS/app cap for this tree; do not thrash rebuilding every 10s.
            degraded("File watch limit reached", false);
            return false;
        }
        int wd = inotify_add_watch(inotify_fd_, dir.c_str(), IN_CLOSE_WRITE | IN_DELETE | IN_MOVED_FROM |
            IN_MOVED_TO | IN_CREATE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW);
        if (wd < 0) {
            const int err = errno;
            const bool is_permanent = (err == EACCES || err == EPERM || err == ENOSPC);
            degraded("Cannot watch " + dir + ": " + std::strerror(err), !is_permanent);
            return false;
        }
        wd_to_path_[wd] = dir;
        return true;
    };

    if (!add(root_path) || !recursive_) return;

    // On spinning HDDs, yield briefly every 128 watched directories so initial watch
    // registration does not starve ScanCoordinator / ThumbnailPipeline for head seeks.
    const bool slow_rotational = platform::query_device_storage(root_path).rotational;
    size_t dirs_walked = 0;

    // Iterative POSIX opendir/readdir walker: skips unreadable subdirs without aborting sibling watches.
    std::vector<std::string> stack;
    stack.push_back(root_path);

    while (!stack.empty() && !stop_requested_) {
        if (slow_rotational && (++dirs_walked & 127) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (stop_requested_) break;
        }
        std::string cur = std::move(stack.back());
        stack.pop_back();

        DIR* dp = opendir(cur.c_str());
        if (!dp) {
            const int err = errno;
            const bool is_permanent = (err == EACCES || err == EPERM);
            degraded("Some directories could not be watched: " + std::string(std::strerror(err)), !is_permanent);
            continue;
        }

        const bool has_slash = (!cur.empty() && cur.back() == '/');
        struct dirent* ent = nullptr;
        while (!stop_requested_ && (ent = readdir(dp)) != nullptr) {
            const char* name = ent->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
            if (is_ignored_directory_name(name)) continue;

            bool is_dir = false;
#ifdef DT_DIR
            if (ent->d_type == DT_DIR) {
                is_dir = true;
            } else if (ent->d_type != DT_UNKNOWN) {
                continue;
            }
#endif
            std::string child;
            child.reserve(cur.size() + 1 + std::strlen(name));
            child.append(cur);
            if (!has_slash) child.push_back('/');
            child.append(name);

            if (!is_dir) {
                struct stat st{};
                if (lstat(child.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            }

            if (is_cache_or_db_path(child)) continue;
            if (add(child)) {
                stack.push_back(std::move(child));
            } else if (wd_to_path_.size() >= 16384) {
                break;
            }
        }
        closedir(dp);
    }
}

void InotifyWatcher::remove_subtree(const std::string& path) {
    for (auto it = wd_to_path_.begin(); it != wd_to_path_.end();) {
        if (path_is_within(it->second, path)) {
            inotify_rm_watch(inotify_fd_, it->first);
            it = wd_to_path_.erase(it);
        } else ++it;
    }
}

void InotifyWatcher::expire_renames() {
    const auto now = Clock::now();
    for (auto it = pending_renames_.begin(); it != pending_renames_.end();) {
        if (now - it->second.time >= std::chrono::milliseconds(250)) {
            if (it->second.directory) remove_subtree(it->second.path);
            it = pending_renames_.erase(it);
            changed();
        } else ++it;
    }
}

void InotifyWatcher::handle_event(const inotify_event& event) {
    // Overflow and watch lifecycle events have no filename.
    if (event.mask & IN_Q_OVERFLOW) {
        degraded("File notifications overflowed; reconciling the directory", true);
        rebuild_ = true;
        return;
    }
    const auto entry = wd_to_path_.find(event.wd);
    if (entry == wd_to_path_.end()) return;
    const std::string dir = entry->second;
    if (event.mask & IN_IGNORED) { wd_to_path_.erase(entry); changed(); return; }
    if (event.mask & (IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) {
        changed();
        if (dir == directory_ || (event.mask & IN_UNMOUNT)) rebuild_ = true;
        if (event.mask & IN_UNMOUNT) degraded("A watched filesystem was unmounted", true);
    }
    if (event.len == 0) return;
    const std::string path = (fs::path(dir) / event.name).lexically_normal().string();
    if (is_cache_or_db_path(path)) return;
    const bool directory = event.mask & IN_ISDIR;
    // Pair all names: editors commonly rename a non-image temporary file over an image.
    if (event.mask & IN_MOVED_FROM) {
        pending_renames_[event.cookie] = {path, directory, Clock::now()};
        return;
    }
    if (event.mask & IN_MOVED_TO) {
        auto from = pending_renames_.find(event.cookie);
        if (from != pending_renames_.end()) {
            const std::string old_path = from->second.path;
            if (directory) for (auto& watch : wd_to_path_)
                if (path_is_within(watch.second, old_path)) watch.second = path + watch.second.substr(old_path.size());
            auto rename = UpdateEvent::make_image_renamed(old_path, path);
            rename.type = UpdateEvent::Type::FILESYSTEM_RENAMED;
            update_queue_.enqueue(std::move(rename));
            pending_renames_.erase(from);
        }
        if (directory && recursive_) add_watch_recursive(path);
        changed();
    } else if (event.mask & (IN_CREATE | IN_CLOSE_WRITE | IN_DELETE | IN_ATTRIB)) {
        if (directory && recursive_ && (event.mask & IN_CREATE)) add_watch_recursive(path);
        if (directory && (event.mask & IN_DELETE)) remove_subtree(path);
        changed();
    }
}

void InotifyWatcher::watch_thread_func() {
    auto install_initial_watches = [this]() {
        if (!watch_dirs_.empty()) {
            for (const auto& d : watch_dirs_) add_watch_recursive(normalize_path(d));
        } else {
            add_watch_recursive(directory_);
        }
    };
    install_initial_watches();
    // Rescan after watch installation closes the initial scan/registration race.
    changed();
    int backoff_seconds = 10;
    auto retry_at = Clock::now() + std::chrono::seconds(backoff_seconds);
    alignas(inotify_event) char buffer[65536];
    while (!stop_requested_) {
        pollfd fd{inotify_fd_, POLLIN, 0};
        const int ready = poll(&fd, 1, 100);
        if (ready < 0 && errno != EINTR) { degraded("File watcher read failed", true); break; }
        for (;;) {
            ssize_t len = read(inotify_fd_, buffer, sizeof(buffer));
            if (len <= 0) {
                if (len < 0 && errno != EAGAIN && errno != EINTR) degraded("File watcher read failed", true);
                break;
            }
            for (size_t offset = 0; offset + sizeof(inotify_event) <= size_t(len);) {
                const auto& event = *reinterpret_cast<const inotify_event*>(buffer + offset);
                if (offset + sizeof(event) + event.len > size_t(len)) { rebuild_ = true; changed(); break; }
                handle_event(event);
                offset += sizeof(event) + event.len;
            }
            if (stop_requested_) break;
        }
        expire_renames();
        // Only rebuild on explicit overflow/unmount/move-self or transient failure with backoff.
        // Permanent errors (EACCES, watch cap) keep existing healthy watches alive without thrashing.
        if (rebuild_ || (transient_degraded_ && Clock::now() >= retry_at)) {
            rebuild_ = false;
            degraded_ = false;
            transient_degraded_ = false;
            close(inotify_fd_);
            inotify_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            wd_to_path_.clear();
            pending_renames_.clear();
            if (inotify_fd_ < 0) { degraded("Could not restart file watching", true); break; }
            install_initial_watches();
            if (transient_degraded_) {
                backoff_seconds = std::min(backoff_seconds * 2, 300);
            } else {
                backoff_seconds = 10;
            }
            retry_at = Clock::now() + std::chrono::seconds(backoff_seconds);
            changed();
        }
        if (changed_) {
            update_queue_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::FILESYSTEM_CHANGED, ""));
            changed_ = false;
        }
    }
}
