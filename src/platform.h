#pragma once

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// Platform abstraction seam for OS-specific operations (directory iteration,
// file stat/identity, process launching, process IDs, thread-safe local time,
// glob expansion, wildcard matching, memory queries, storage hints).
// Implemented in platform_posix.cpp (Linux/macOS/BSD) and platform_win32.cpp (Windows).
namespace platform {

struct RawFileStamp {
    uint64_t device = 0;
    uint64_t inode = 0;
    uint64_t size = 0;
    int64_t modified_ns = 0;
    int64_t changed_ns = 0;
    bool is_regular = false;
};

struct DirEntry {
    std::string name;
    bool is_dir = false;
    bool is_reg = false;
    bool is_symlink = false;
    bool type_known = false;
};

enum class DirReadStatus {
    OK,
    PERMISSION_DENIED,
    NOT_FOUND,
    IO_ERROR
};

struct DeviceStorageInfo {
    uint64_t device_id = 0;   // st_dev on POSIX (0 = unknown)
    bool rotational = false;  // true on spinning HDDs; false on SSD/NVMe/unknown
};

uint64_t current_process_id();
bool local_time(std::time_t t, std::tm& out);
bool stat_file(const std::string& path, RawFileStamp& out);
DirReadStatus read_directory(const std::string& dir_path, std::vector<DirEntry>& entries_out);
bool expand_glob(const std::string& pattern, std::vector<std::string>& matches_out);
bool wildcard_match(std::string_view pattern, std::string_view text);
uint64_t total_memory_bytes();

bool is_executable_file(const std::string& path);
char path_list_separator();
bool spawn_detached(const std::vector<std::string>& args, std::string* error_out = nullptr);
bool open_with_system_default(const std::string& path, std::string* error_out = nullptr);
bool set_env(const char* name, const char* value);
void unset_env(const char* name);

inline int seek_file64(std::FILE* fp, int64_t offset, int origin) {
#if defined(_WIN32)
    return _fseeki64(fp, offset, origin);
#else
    return ::fseeko(fp, static_cast<off_t>(offset), origin);
#endif
}

// Storage characteristics & rotational-HDD I/O helpers (cached per device_id).
bool is_device_rotational(uint64_t device_id);
DeviceStorageInfo query_device_storage(const std::string& path);
void advise_sequential_read(std::FILE* fp);

// Serializes disk reads per physical rotational device_id so multiple decode workers
// stream sequentially from a spinning HDD while decoding in parallel on CPU.
// On SSD/NVMe/unknown devices, returns an unlocked guard with zero contention.
class DeviceReadGuard {
public:
    DeviceReadGuard() = default;
    explicit DeviceReadGuard(uint64_t device_id);
    DeviceReadGuard(DeviceReadGuard&&) noexcept = default;
    DeviceReadGuard& operator=(DeviceReadGuard&&) noexcept = default;
    void unlock() { if (lock_.owns_lock()) lock_.unlock(); }
    bool is_serialized() const { return lock_.owns_lock(); }
private:
    std::unique_lock<std::mutex> lock_;
};

} // namespace platform
