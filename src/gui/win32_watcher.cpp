#include "win32_watcher.h"
#include "../utils.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::wstring utf8_to_wide_w(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8_w(const wchar_t* ws, size_t wlen) {
    if (!ws || wlen == 0) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, static_cast<int>(wlen), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, static_cast<int>(wlen), out.data(), len, nullptr, nullptr);
    return out;
}

} // namespace

Win32Watcher::~Win32Watcher() {
    stop();
}

void Win32Watcher::start(const std::string& directory,
                         moodycamel::ConcurrentQueue<UpdateEvent>& update_queue,
                         uint64_t session) {
    stop();
    stop_requested_ = false;
    publisher_ = std::make_unique<EventPublisher>(update_queue, session, &stop_requested_);
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    std::vector<std::string> dirs;
    if (!watch_dirs_.empty()) {
        dirs = watch_dirs_;
    } else if (!directory.empty()) {
        dirs.push_back(directory);
    }
    if (dirs.empty()) return;

    worker_ = std::thread(&Win32Watcher::watch_loop, this, std::move(dirs));
}

void Win32Watcher::stop() {
    stop_requested_ = true;
    if (stop_event_) {
        SetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    publisher_.reset();
}

void Win32Watcher::watch_loop(std::vector<std::string> dirs) {
    struct WatchSlot {
        std::string root;
        HANDLE dir_handle = INVALID_HANDLE_VALUE;
        HANDLE io_event = nullptr;
        OVERLAPPED overlapped{};
        std::vector<uint8_t> buffer;
        bool pending = false;
    };

    std::vector<WatchSlot> slots;
    slots.reserve(dirs.size());

    constexpr DWORD kNotifyFilter =
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;

    auto issue_read = [&](WatchSlot& s) {
        ResetEvent(s.io_event);
        std::memset(&s.overlapped, 0, sizeof(s.overlapped));
        s.overlapped.hEvent = s.io_event;
        DWORD bytes = 0;
        BOOL ok = ReadDirectoryChangesW(
            s.dir_handle,
            s.buffer.data(),
            static_cast<DWORD>(s.buffer.size()),
            recursive_ ? TRUE : FALSE,
            kNotifyFilter,
            &bytes,
            &s.overlapped,
            nullptr);
        s.pending = (ok != FALSE);
    };

    for (const auto& d : dirs) {
        std::wstring wd = utf8_to_wide_w(d);
        HANDLE h = CreateFileW(
            wd.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        WatchSlot slot;
        slot.root = normalize_path(d);
        slot.dir_handle = h;
        slot.io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        slot.buffer.resize(64 * 1024);
        slots.push_back(std::move(slot));
    }

    if (slots.empty()) return;
    // Cap concurrent WaitForMultipleObjects handles safely below MAXIMUM_WAIT_OBJECTS (64)
    if (slots.size() > 60) {
        for (size_t i = 60; i < slots.size(); ++i) {
            CloseHandle(slots[i].dir_handle);
            CloseHandle(slots[i].io_event);
        }
        slots.resize(60);
    }

    for (auto& s : slots) issue_read(s);

    std::vector<HANDLE> wait_handles;
    wait_handles.reserve(slots.size() + 1);
    wait_handles.push_back(static_cast<HANDLE>(stop_event_));
    for (const auto& s : slots) wait_handles.push_back(s.io_event);

    while (!stop_requested_) {
        DWORD res = WaitForMultipleObjects(
            static_cast<DWORD>(wait_handles.size()),
            wait_handles.data(),
            FALSE,
            500);
        if (stop_requested_ || res == WAIT_OBJECT_0) break;
        if (res > WAIT_OBJECT_0 && res < WAIT_OBJECT_0 + wait_handles.size()) {
            WatchSlot& slot = slots[res - WAIT_OBJECT_0 - 1];
            DWORD transferred = 0;
            if (GetOverlappedResult(slot.dir_handle, &slot.overlapped, &transferred, FALSE) && transferred > 0) {
                std::string pending_rename_old;
                const uint8_t* ptr = slot.buffer.data();
                while (true) {
                    const auto* fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(ptr);
                    std::string rel = wide_to_utf8_w(fni->FileName, fni->FileNameLength / sizeof(wchar_t));
                    std::string full = normalize_path((fs::path(slot.root) / rel).string());
                    if (!is_cache_or_db_path(full)) {
                        if (fni->Action == FILE_ACTION_RENAMED_OLD_NAME) {
                            pending_rename_old = full;
                        } else if (fni->Action == FILE_ACTION_RENAMED_NEW_NAME && !pending_rename_old.empty()) {
                            if (publisher_) {
                                publisher_->enqueue(UpdateEvent::make_filesystem_renamed(pending_rename_old, full));
                            }
                            pending_rename_old.clear();
                        } else {
                            if (publisher_) {
                                publisher_->enqueue(UpdateEvent::make_filesystem_changed(full));
                            }
                        }
                    }
                    if (fni->NextEntryOffset == 0) break;
                    ptr += fni->NextEntryOffset;
                }
            }
            if (!stop_requested_) issue_read(slot);
        }
    }

    for (auto& s : slots) {
        CancelIo(s.dir_handle);
        CloseHandle(s.dir_handle);
        CloseHandle(s.io_event);
    }
}
