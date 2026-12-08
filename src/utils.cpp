/*
 * utils.cpp - Utility functions for picscan
 *
 * Copyright (c) 2025 Clifford Yapp
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "utils.h"
#include "platform.h"
#include "archive_image_provider.h"
#include "djvu_image_reader.h"
#include "pdf_image_provider.h"
#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <xxhash.h>

// Timer implementation
void Timer::start(const std::string& phase) {
    active_timers_[phase] = std::chrono::high_resolution_clock::now();
}

void Timer::stop(const std::string& phase) {
    auto it = active_timers_.find(phase);
    if (it != active_timers_.end()) {
	auto end_time = std::chrono::high_resolution_clock::now();
	auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - it->second);
	phase_times_[phase] += duration;
	active_timers_.erase(it);
    }
}

void Timer::print_summary() const {
    if (phase_times_.empty()) {
	std::cout << "No timing data recorded." << std::endl;
	return;
    }

    std::cout << "\n=== Timing Summary ===" << std::endl;
    std::cout << std::left << std::setw(25) << "Phase" << "Time (seconds)" << std::endl;
    std::cout << std::string(40, '-') << std::endl;

    auto total_time = std::chrono::milliseconds(0);
    for (const auto& entry : phase_times_) {
	total_time += entry.second;
    }

    for (const auto& entry : phase_times_) {
	double seconds = entry.second.count() / 1000.0;
	double percentage = (total_time.count() > 0) ? (entry.second.count() * 100.0 / total_time.count()) : 0.0;
	std::cout << std::left << std::setw(25) << entry.first
	    << std::fixed << std::setprecision(3) << seconds
	    << " (" << std::setprecision(1) << percentage << "%)" << std::endl;
    }

    std::cout << std::string(40, '-') << std::endl;
    std::cout << std::left << std::setw(25) << "TOTAL"
	<< std::fixed << std::setprecision(3) << (total_time.count() / 1000.0) << std::endl;
}

// StatusReporter implementation
StatusReporter::StatusReporter(int interval_seconds)
    : interval_seconds_(interval_seconds), current_status_("Initializing..."),
    total_count_(0), current_count_(0), running_(false) {
    }

StatusReporter::~StatusReporter() {
    stop();
}

void StatusReporter::update_status(const std::string& message) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    current_status_ = message;
}

void StatusReporter::set_total_count(int total) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    total_count_ = total;
}

void StatusReporter::set_current_count(int current) {
    std::lock_guard<std::mutex> lock(status_mutex_);
    current_count_ = current;
}

void StatusReporter::start() {
    std::lock_guard<std::mutex> lock(status_mutex_);
    if (running_) return;

    running_ = true;
    reporter_thread_ = std::thread(&StatusReporter::report_thread, this);
}

void StatusReporter::stop() {
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        if (!running_) return;
        running_ = false;
    }
    stop_cv_.notify_all();
    if (reporter_thread_.joinable()) {
        reporter_thread_.join();
    }
}

void StatusReporter::report_thread() {
    std::unique_lock<std::mutex> lock(status_mutex_);
    while (running_) {
        if (stop_cv_.wait_for(lock, std::chrono::seconds(interval_seconds_), [this] { return !running_; })) {
            break;
        }
        if (!running_) break;

        std::cout << "[STATUS] " << current_status_;
        if (total_count_ > 0) {
            std::cout << " (" << current_count_ << "/" << total_count_ << " - "
                << std::fixed << std::setprecision(1)
                << (current_count_ * 100.0 / total_count_) << "%)";
        }
        std::cout << std::endl;
    }
}


bool normalized_path_is_within(std::string_view path, std::string_view directory) {
    while (directory.size() > 1 && (directory.back() == '/' || directory.back() == '\\')) {
        directory.remove_suffix(1);
    }
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
        path.remove_suffix(1);
    }
    if (directory.empty()) return false;
    if (directory == "/") return !path.empty() && path.front() == '/';
    if (path.size() < directory.size()) return false;
    if (path.compare(0, directory.size(), directory) != 0) return false;
    return path.size() == directory.size() || path[directory.size()] == '/' || path[directory.size()] == '\\';
}

static bool fast_path_is_within(std::string_view path, std::string_view root) {
    if (root.empty()) return false;
    // Fast zero-allocation path when both are already clean absolute paths without /./ or /../
    if (!path.empty() && path.front() == '/' && root.front() == '/' &&
        path.find("/.") == std::string_view::npos && root.find("/.") == std::string_view::npos) {
        return normalized_path_is_within(path, root);
    }
    return path_is_within(std::string(path), std::string(root));
}

std::string get_picexplore_cache_dir(bool create_if_missing) {
    struct CachedEnvDir {
        std::string last_override, last_xdg, last_home;
        std::string resolved;
        bool initialized = false;
    };
    thread_local CachedEnvDir env_cache;
    const char* override_dir = getenv("PICEXPLORE_CACHE_DIR");
    const char* xdg = getenv("XDG_CACHE_HOME");
#if defined(_WIN32)
    const char* home = getenv("LOCALAPPDATA");
    if (!home || !home[0]) home = getenv("USERPROFILE");
#else
    const char* home = getenv("HOME");
#endif
    std::string_view ov = override_dir ? std::string_view(override_dir) : std::string_view();
    std::string_view xv = xdg ? std::string_view(xdg) : std::string_view();
    std::string_view hv = home ? std::string_view(home) : std::string_view();

    if (!env_cache.initialized || env_cache.last_override != ov || env_cache.last_xdg != xv || env_cache.last_home != hv) {
        env_cache.last_override.assign(ov);
        env_cache.last_xdg.assign(xv);
        env_cache.last_home.assign(hv);
        if (!ov.empty()) {
            env_cache.resolved = normalize_path(env_cache.last_override);
        } else if (!xv.empty()) {
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_xdg) / "picexplore").string());
        } else if (!hv.empty()) {
#if defined(_WIN32)
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_home) / "picexplore").string());
#elif defined(__APPLE__)
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_home) / "Library/Caches/picexplore").string());
#else
            env_cache.resolved = normalize_path((std::filesystem::path(env_cache.last_home) / ".cache/picexplore").string());
#endif
        } else {
            env_cache.resolved = (std::filesystem::temp_directory_path() / "picexplore").string();
        }
        env_cache.initialized = true;
    }

    if (create_if_missing && !env_cache.resolved.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(env_cache.resolved, ec);
    }
    return env_cache.resolved;
}

bool is_ignored_directory_name(std::string_view dir_name) {
    return dir_name == ".git" || dir_name == ".hg" || dir_name == ".svn" ||
           dir_name == ".bzr" || dir_name == ".cache" || dir_name == ".thumbnails" ||
           dir_name == ".Trash" || dir_name == ".Trash-1000" ||
           dir_name == "node_modules" || dir_name == "__pycache__";
}

bool is_cache_or_db_path(const std::string& path, const std::string& db_path) {
    if (path.empty()) return false;

    std::string_view p = path;
    // Fast filename check first (zero allocations)
    size_t last_slash = p.find_last_of("/\\");
    std::string_view filename = (last_slash == std::string_view::npos) ? p : p.substr(last_slash + 1);

    if (filename == "images.db" || filename == "images.db-lock" ||
        filename == "cache.db" || filename == "cache.db-lock" ||
        filename == "thumbnails.db" || filename == "thumbnails.db-lock" ||
        filename == "data.mdb" || filename == "lock.mdb" ||
        filename == ".picexplore") {
        return true;
    }

    if (fast_path_is_within(p, "/tmp/picexplore")) return true;
    if (fast_path_is_within(p, get_picexplore_cache_dir(false))) return true;

    if (!db_path.empty()) {
        std::string_view dbv(db_path);
        if (!p.empty() && p.front() == '/' && dbv.front() == '/' &&
            p.find("/.") == std::string_view::npos && dbv.find("/.") == std::string_view::npos) {
            if (p == dbv) return true;
            if (p.size() == dbv.size() + 5 && p.compare(0, dbv.size(), dbv) == 0 &&
                p.compare(dbv.size(), 5, "-lock") == 0) return true;
        } else {
            std::string np = normalize_path(path);
            std::string ndb = normalize_path(db_path);
            if (np == ndb || np == ndb + "-lock") return true;
        }
    }

    return false;
}

bool read_and_hash_image_bytes(const std::string& filepath, std::vector<uint8_t>& bytes_out,
                               std::string& hash_out, const std::atomic<bool>* cancelled) {
    bytes_out.clear();
    hash_out.clear();
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    const auto vp = parse_virtual_image_path(filepath);
    if (vp.is_virtual) {
        if (vp.kind == ContainerKind::Pdf || vp.kind == ContainerKind::Djvu ||
            vp.kind == ContainerKind::MultiTiff) return false;
        if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes_out, cancelled) ||
            bytes_out.empty()) {
            bytes_out.clear();
            return false;
        }
    } else {
        constexpr uint64_t MAX_SINGLE_READ_BYTES = 32ULL * 1024 * 1024;
        FileStamp st;
        if (!read_file_stamp(filepath, st) || st.size == 0 || st.size > MAX_SINGLE_READ_BYTES) {
            return false;
        }
        // On spinning HDDs, serialize disk reads per physical device so concurrent
        // thumbnail workers don't thrash the disk head; release before hashing/decoding!
        platform::DeviceReadGuard io_guard(st.device);
        if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

        FILE* fp = fopen(filepath.c_str(), "rb");
        if (!fp) return false;
        platform::advise_sequential_read(fp);
        bytes_out.resize(static_cast<size_t>(st.size));
        size_t total = 0;
        while (total < bytes_out.size()) {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) {
                fclose(fp);
                bytes_out.clear();
                return false;
            }
            const size_t chunk = std::min<size_t>(262144, bytes_out.size() - total);
            const size_t got = fread(bytes_out.data() + total, 1, chunk, fp);
            if (got == 0) break;
            total += got;
        }
        const bool ok = !ferror(fp) && total == bytes_out.size();
        fclose(fp);
        io_guard.unlock();
        if (!ok) {
            bytes_out.clear();
            return false;
        }
    }

    XXH128_hash_t hash = XXH3_128bits(bytes_out.data(), bytes_out.size());
    char hash_str[33];
    snprintf(hash_str, sizeof(hash_str), "%016llx%016llx",
             static_cast<unsigned long long>(hash.high64),
             static_cast<unsigned long long>(hash.low64));
    hash_out = hash_str;
    return true;
}

bool compute_file_hash(const std::string& filepath, std::string& hash_out, const std::atomic<bool>* cancelled) {
    hash_out.clear();
    const auto vp = parse_virtual_image_path(filepath);
    if (vp.is_virtual) {
        if (vp.kind == ContainerKind::Pdf) {
            return default_pdf_image_provider().compute_image_hash(vp.container_path, vp.obj_num, hash_out, cancelled);
        }
        if (vp.kind == ContainerKind::Djvu) {
            return default_djvu_image_provider().compute_page_hash(vp.container_path, vp.page, hash_out, cancelled);
        }
        if (vp.kind == ContainerKind::MultiTiff) {
            return compute_tiff_page_hash(vp.container_path, vp.page, hash_out, cancelled);
        }
        std::vector<uint8_t> bytes;
        if (!default_archive_image_provider().extract_member(vp.container_path, vp.member_path, bytes, cancelled) ||
            bytes.empty()) {
            return false;
        }
        XXH128_hash_t hash = XXH3_128bits(bytes.data(), bytes.size());
        char hash_str[33];
        snprintf(hash_str, sizeof(hash_str), "%016llx%016llx",
                 (unsigned long long)hash.high64, (unsigned long long)hash.low64);
        hash_out = hash_str;
        return true;
    }

    FileStamp st;
    const uint64_t dev_id = read_file_stamp(filepath, st) ? st.device : 0;
    platform::DeviceReadGuard io_guard(dev_id);
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) return false;
    platform::advise_sequential_read(fp);

    XXH3_state_t* state = XXH3_createState();
    if (!state) {
        fclose(fp);
        return false;
    }
    XXH3_128bits_reset(state);

    char buf[262144];
    size_t bytes_read = 0;
    while (!(cancelled && cancelled->load()) && (bytes_read = fread(buf, 1, sizeof(buf), fp)) > 0) {
        XXH3_128bits_update(state, buf, bytes_read);
    }
    const bool complete = !ferror(fp) && !(cancelled && cancelled->load());
    fclose(fp);
    io_guard.unlock();
    if (!complete) { XXH3_freeState(state); return false; }

    XXH128_hash_t hash = XXH3_128bits_digest(state);
    XXH3_freeState(state);

    char hash_str[33];
    snprintf(hash_str, sizeof(hash_str), "%016llx%016llx",
             (unsigned long long)hash.high64, (unsigned long long)hash.low64);
    hash_out = hash_str;
    return true;
}

// Local Variables:
// tab-width: 8
// mode: C++
// c-basic-offset: 4
// indent-tabs-mode: t
// c-file-style: "stroustrup"
// End:
// ex: shiftwidth=4 tabstop=8 cino=N-s


#include <sys/stat.h>

bool read_file_stamp(const std::string& path, FileStamp& stamp) {
    stamp = {};
    const auto vp = parse_virtual_image_path(path);
    const std::string& target = vp.is_virtual ? vp.container_path : path;
    struct stat info{};
    if (stat(target.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return false;
    stamp.device = info.st_dev;
    stamp.inode = info.st_ino;
    stamp.size = info.st_size;
#if defined(__APPLE__)
    stamp.modified_ns = int64_t(info.st_mtimespec.tv_sec) * 1000000000LL + info.st_mtimespec.tv_nsec;
    stamp.changed_ns = int64_t(info.st_ctimespec.tv_sec) * 1000000000LL + info.st_ctimespec.tv_nsec;
#else
    stamp.modified_ns = int64_t(info.st_mtim.tv_sec) * 1000000000LL + info.st_mtim.tv_nsec;
    stamp.changed_ns = int64_t(info.st_ctim.tv_sec) * 1000000000LL + info.st_ctim.tv_nsec;
#endif
    stamp.valid = true;
    return true;
}

std::string normalize_path(const std::string& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    return error ? std::filesystem::path(path).lexically_normal().string() : absolute.lexically_normal().string();
}

bool path_is_within(const std::string& path, const std::string& directory) {
    const auto p = std::filesystem::path(path).lexically_normal();
    const auto root = std::filesystem::path(directory).lexically_normal();
    auto pi = p.begin();
    for (auto ri = root.begin(); ri != root.end(); ++ri) {
        if (ri->empty()) continue; // trailing directory separators do not add a component
        if (pi == p.end() || *pi != *ri) return false;
        ++pi;
    }
    return true;
}

#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <cerrno>
#include <cstring>

bool find_executable_in_path(const std::string& exe_name) {
    if (exe_name.empty()) return false;
    namespace fs = std::filesystem;
    auto is_exec_file = [](const fs::path& p) {
        std::error_code ec;
        return fs::exists(p, ec) && !fs::is_directory(p, ec) && access(p.c_str(), X_OK) == 0;
    };
    if (exe_name.find('/') != std::string::npos) {
        return is_exec_file(exe_name);
    }
    const char* path_env = getenv("PATH");
    if (!path_env) return false;
    std::string_view sv(path_env);
    size_t start = 0;
    while (start <= sv.size()) {
        size_t end = sv.find(':', start);
        std::string_view dir = (end == std::string_view::npos) ? sv.substr(start) : sv.substr(start, end - start);
        if (!dir.empty() && is_exec_file(fs::path(dir) / exe_name)) {
            return true;
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return false;
}

std::vector<ExternalEditorInfo> detect_external_editors(const std::string& custom_editor) {
    static const ExternalEditorInfo candidates[] = {
        {"GIMP", "gimp"},
        {"Krita", "krita"},
        {"Darktable", "darktable"},
        {"RawTherapee", "rawtherapee"},
        {"Inkscape", "inkscape"},
        {"Pinta", "pinta"},
        {"MyPaint", "mypaint"},
        {"LazPaint", "lazpaint"},
        {"ImageMagick (display)", "display"},
        {"System Default (xdg-open)", "xdg-open"},
    };
    std::vector<ExternalEditorInfo> found;
    if (!custom_editor.empty()) {
        found.push_back({"Custom (" + custom_editor + ")", custom_editor});
    }
    for (const auto& c : candidates) {
        if (c.command == custom_editor) continue;
        if (find_executable_in_path(c.command)) {
            found.push_back(c);
        }
    }
    return found;
}

std::vector<std::string> split_command_args(const std::string& command_str, const std::string& filepath) {
    std::vector<std::string> tokens;
    std::string cur;
    bool in_token = false;
    char quote = 0;

    for (size_t i = 0; i < command_str.size(); ++i) {
        char c = command_str[i];
        if (quote != 0) {
            if (c == '\\' && quote == '"' && i + 1 < command_str.size()) {
                cur.push_back(command_str[++i]);
            } else if (c == quote) {
                quote = 0;
            } else {
                cur.push_back(c);
            }
            in_token = true;
        } else if (c == '\'' || c == '"') {
            quote = c;
            in_token = true;
        } else if (c == '\\' && i + 1 < command_str.size()) {
            cur.push_back(command_str[++i]);
            in_token = true;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (in_token) {
                tokens.push_back(std::move(cur));
                cur.clear();
                in_token = false;
            }
        } else {
            cur.push_back(c);
            in_token = true;
        }
    }
    if (in_token) {
        tokens.push_back(std::move(cur));
    }
    if (tokens.empty()) return tokens;

    bool replaced = false;
    for (auto& tok : tokens) {
        size_t pos = 0;
        while ((pos = tok.find("%f", pos)) != std::string::npos) {
            tok.replace(pos, 2, filepath);
            pos += filepath.size();
            replaced = true;
        }
        pos = 0;
        while ((pos = tok.find("{}", pos)) != std::string::npos) {
            tok.replace(pos, 2, filepath);
            pos += filepath.size();
            replaced = true;
        }
    }
    if (!replaced && !filepath.empty()) {
        tokens.push_back(filepath);
    }
    return tokens;
}

bool launch_external_editor(const std::string& command_str, const std::string& filepath, std::string* error_out) {
    if (filepath.empty()) {
        if (error_out) *error_out = "No image file path specified.";
        return false;
    }
    auto args = split_command_args(command_str, filepath);
    if (args.empty() || args[0].empty()) {
        if (error_out) *error_out = "No editor command specified.";
        return false;
    }

    // Build argv before fork() so the child performs no heap allocations (async-signal-safe).
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        if (error_out) *error_out = std::strerror(errno);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        close(pfd[0]);
        close(pfd[1]);
        if (error_out) *error_out = std::strerror(err);
        return false;
    }

    if (pid == 0) {
        close(pfd[0]);
        setsid();
        pid_t grandchild = fork();
        if (grandchild < 0) {
            int err = errno;
            ssize_t wr = write(pfd[1], &err, sizeof(err));
            (void)wr;
            _exit(127);
        }
        if (grandchild > 0) {
            _exit(0);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execvp(argv[0], argv.data());
        int err = errno;
        ssize_t wr = write(pfd[1], &err, sizeof(err));
        (void)wr;
        _exit(127);
    }

    close(pfd[1]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    int child_err = 0;
    ssize_t n = read(pfd[0], &child_err, sizeof(child_err));
    close(pfd[0]);
    if (n > 0) {
        if (error_out) *error_out = std::strerror(child_err);
        return false;
    }
    return true;
}

bool open_with_system_default(const std::string& filepath, std::string* error_out) {
    if (filepath.empty()) {
        if (error_out) *error_out = "No file path specified.";
        return false;
    }
#if defined(__APPLE__)
    return launch_external_editor("open", filepath, error_out);
#elif defined(_WIN32)
    return launch_external_editor("cmd /c start \"\"", filepath, error_out);
#else
    return launch_external_editor("xdg-open", filepath, error_out);
#endif
}
