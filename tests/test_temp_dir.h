#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include "platform.h"

inline std::string make_test_temp_dir(const std::string& prefix) {
    static std::atomic<uint64_t> seq{0};
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed);
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
        (prefix + "-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(n));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir.lexically_normal().generic_string();
}
