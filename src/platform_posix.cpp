#include "platform.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <glob.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

#if defined(__linux__)
#include <sys/sysmacros.h>
#endif

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace platform {

uint64_t current_process_id() {
    return static_cast<uint64_t>(::getpid());
}

bool local_time(std::time_t t, std::tm& out) {
    return ::localtime_r(&t, &out) != nullptr;
}

DirReadStatus read_directory(const std::string& dir_path, std::vector<DirEntry>& entries_out) {
    entries_out.clear();
    DIR* dir = ::opendir(dir_path.c_str());
    if (!dir) {
        if (errno == EACCES || errno == EPERM) return DirReadStatus::PERMISSION_DENIED;
        if (errno == ENOENT || errno == ENOTDIR) return DirReadStatus::NOT_FOUND;
        return DirReadStatus::ERROR;
    }

    errno = 0;
    while (struct dirent* ent = ::readdir(dir)) {
        const char* name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        DirEntry item;
        item.name = name;
#ifdef _DIRENT_HAVE_D_TYPE
        if (ent->d_type != DT_UNKNOWN) {
            item.type_known = true;
            item.is_dir = (ent->d_type == DT_DIR);
            item.is_reg = (ent->d_type == DT_REG);
            item.is_symlink = (ent->d_type == DT_LNK);
        }
#endif
        entries_out.push_back(std::move(item));
    }

    const int read_err = errno;
    ::closedir(dir);
    if (read_err != 0) {
        return (read_err == EACCES || read_err == EPERM)
            ? DirReadStatus::PERMISSION_DENIED
            : DirReadStatus::ERROR;
    }
    return DirReadStatus::OK;
}

bool expand_glob(const std::string& pattern, std::vector<std::string>& matches_out) {
    matches_out.clear();
    glob_t gl{};
    int flags = 0;
#ifdef GLOB_TILDE
    flags |= GLOB_TILDE;
#endif
#ifdef GLOB_BRACE
    flags |= GLOB_BRACE;
#endif
    const int rc = ::glob(pattern.c_str(), flags, nullptr, &gl);
    if (rc == 0) {
        matches_out.reserve(gl.gl_pathc);
        for (size_t i = 0; i < gl.gl_pathc; ++i) {
            if (gl.gl_pathv[i]) matches_out.emplace_back(gl.gl_pathv[i]);
        }
        ::globfree(&gl);
        return true;
    }
    ::globfree(&gl);
    return false;
}

uint64_t total_memory_bytes() {
#if defined(__APPLE__)
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (::sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0) {
        return mem;
    }
    return 0;
#elif defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    const long pages = ::sysconf(_SC_PHYS_PAGES);
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0) {
        return static_cast<uint64_t>(pages) * static_cast<uint64_t>(page_size);
    }
    return 0;
#else
    return 0;
#endif
}

namespace {

std::mutex& device_cache_mutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<uint64_t, bool>& rotational_cache() {
    static std::unordered_map<uint64_t, bool> cache;
    return cache;
}

std::unordered_map<uint64_t, std::unique_ptr<std::mutex>>& device_io_mutexes() {
    static std::unordered_map<uint64_t, std::unique_ptr<std::mutex>> map;
    return map;
}

bool probe_rotational_os(uint64_t device_id) {
#if defined(__linux__)
    const unsigned int maj = major(static_cast<dev_t>(device_id));
    const unsigned int min_ = minor(static_cast<dev_t>(device_id));
    if (maj == 0) return false; // virtual/tmpfs/network pseudo-devices
    char sys_link[64];
    std::snprintf(sys_link, sizeof(sys_link), "/sys/dev/block/%u:%u", maj, min_);
    char resolved[PATH_MAX];
    if (!::realpath(sys_link, resolved)) return false;

    std::string base(resolved);
    auto read_rot = [](const std::string& p, bool& out) -> bool {
        std::ifstream f(p);
        if (!f.is_open()) return false;
        int val = 0;
        if (!(f >> val)) return false;
        out = (val != 0);
        return true;
    };

    bool rot = false;
    if (read_rot(base + "/queue/rotational", rot)) return rot;
    const size_t slash = base.rfind('/');
    if (slash != std::string::npos && slash > 0) {
        if (read_rot(base.substr(0, slash) + "/queue/rotational", rot)) return rot;
    }
    return false;
#else
    (void)device_id;
    return false;
#endif
}

} // namespace

bool is_device_rotational(uint64_t device_id) {
    if (device_id == 0) return false;
    std::lock_guard<std::mutex> lock(device_cache_mutex());
    auto& cache = rotational_cache();
    auto it = cache.find(device_id);
    if (it != cache.end()) return it->second;
    const bool rot = probe_rotational_os(device_id);
    cache[device_id] = rot;
    return rot;
}

DeviceStorageInfo query_device_storage(const std::string& path) {
    DeviceStorageInfo info;
    if (path.empty()) return info;
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return info;
    info.device_id = static_cast<uint64_t>(st.st_dev);
    info.rotational = is_device_rotational(info.device_id);
    return info;
}

void advise_sequential_read(std::FILE* fp) {
#if defined(__linux__) && defined(POSIX_FADV_SEQUENTIAL)
    if (!fp) return;
    const int fd = ::fileno(fp);
    if (fd >= 0) {
        (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    }
#else
    (void)fp;
#endif
}

DeviceReadGuard::DeviceReadGuard(uint64_t device_id) {
    if (!is_device_rotational(device_id)) return;
    std::mutex* dev_mtx = nullptr;
    {
        std::lock_guard<std::mutex> lock(device_cache_mutex());
        auto& map = device_io_mutexes();
        auto& ptr = map[device_id];
        if (!ptr) ptr = std::make_unique<std::mutex>();
        dev_mtx = ptr.get();
    }
    if (dev_mtx) {
        lock_ = std::unique_lock<std::mutex>(*dev_mtx);
    }
}

} // namespace platform
