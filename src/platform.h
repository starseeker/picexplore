#pragma once

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

// Platform abstraction seam for OS-specific operations (directory iteration,
// process IDs, thread-safe local time, glob expansion, memory queries).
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

uint64_t current_process_id();
bool local_time(std::time_t t, std::tm& out);
DirReadStatus read_directory(const std::string& dir_path, std::vector<DirEntry>& entries_out);
bool expand_glob(const std::string& pattern, std::vector<std::string>& matches_out);
uint64_t total_memory_bytes();

} // namespace platform
