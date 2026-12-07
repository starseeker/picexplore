#pragma once

#include <cstdint>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

// Platform abstraction seam for OS-specific operations (directory iteration,
// process IDs, thread-safe local time, glob expansion, memory queries, storage hints).
// Currently implemented in platform_posix.cpp for Linux/macOS/POSIX;
// Windows can provide platform_win32.cpp without touching core/GUI callers.
namespace platform {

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
    ERROR
};

struct DeviceStorageInfo {
    uint64_t device_id = 0;   // st_dev on POSIX (0 = unknown)
    bool rotational = false;  // true on spinning HDDs; false on SSD/NVMe/unknown
};

uint64_t current_process_id();
bool local_time(std::time_t t, std::tm& out);
DirReadStatus read_directory(const std::string& dir_path, std::vector<DirEntry>& entries_out);
bool expand_glob(const std::string& pattern, std::vector<std::string>& matches_out);
uint64_t total_memory_bytes();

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
