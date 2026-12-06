#include "platform.h"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <glob.h>
#include <unistd.h>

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

} // namespace platform
