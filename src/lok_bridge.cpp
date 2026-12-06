#include "lok_bridge.h"
#include "platform.h"
#include "utils.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>
#include <xxhash.h>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace fs = std::filesystem;

namespace {

constexpr uint64_t MAX_LOK_CACHE_BYTES = 512ULL * 1024 * 1024;
constexpr int LOK_INIT_TIMEOUT_MS = 20000;
constexpr int LOK_CONVERT_TIMEOUT_MS = 15000;
constexpr auto LOK_IDLE_SHUTDOWN = std::chrono::seconds(30);

bool ends_with_ci_lok(std::string_view s, const char* suffix) {
    const size_t sl = std::strlen(suffix);
    if (s.size() < sl) return false;
    const size_t off = s.size() - sl;
    for (size_t i = 0; i < sl; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

// Fast magic-byte pre-check to reject misnamed/corrupt files in <0.1 ms before
// sending them to LibreOffice (which can otherwise hang in interactive ASCII import).
bool validate_legacy_doc_magic(const std::string& doc_path) {
    std::ifstream in(doc_path, std::ios::binary);
    if (!in.is_open()) return false;
    uint8_t hdr[64]{};
    in.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    const size_t n = static_cast<size_t>(in.gcount());
    if (n < 4) return false;

    const bool is_ole2 = (n >= 8 && hdr[0] == 0xD0 && hdr[1] == 0xCF && hdr[2] == 0x11 && hdr[3] == 0xE0 &&
                          hdr[4] == 0xA1 && hdr[5] == 0xB1 && hdr[6] == 0x1A && hdr[7] == 0xE1);
    const bool is_zip  = (hdr[0] == 0x50 && hdr[1] == 0x4B && hdr[2] == 0x03 && hdr[3] == 0x04);
    const bool is_wpd  = (hdr[0] == 0xFF && hdr[1] == 'W' && hdr[2] == 'P' && hdr[3] == 'C');
    const bool is_riff = (hdr[0] == 'R' && hdr[1] == 'I' && hdr[2] == 'F' && hdr[3] == 'F');

    // Skip optional UTF-8 BOM and leading whitespace for text-header formats (RTF/XML/HTML)
    size_t p = 0;
    if (n >= 3 && hdr[0] == 0xEF && hdr[1] == 0xBB && hdr[2] == 0xBF) p = 3;
    while (p < n && (hdr[p] == ' ' || hdr[p] == '\t' || hdr[p] == '\r' || hdr[p] == '\n')) ++p;
    auto starts_at = [&](const char* lit) {
        const size_t len = std::strlen(lit);
        if (p + len > n) return false;
        for (size_t i = 0; i < len; ++i) {
            if (std::tolower(hdr[p + i]) != std::tolower(static_cast<unsigned char>(lit[i]))) return false;
        }
        return true;
    };
    const bool is_rtf = starts_at("{\\rtf");
    const bool is_xml_or_html = starts_at("<?xml") || starts_at("<html") || starts_at("<!doctype") ||
                                starts_at("<abiword") || starts_at("mime-version:");
    // Classic Word 2.0 / BIFF2-5 Excel / Write binary headers
    const bool is_old_ms_word = (hdr[0] == 0xDB && hdr[1] == 0xA5) || (hdr[0] == 0x31 && hdr[1] == 0xBE);
    const bool is_old_biff    = (hdr[0] == 0x09 && (hdr[1] == 0x00 || hdr[1] == 0x02 || hdr[1] == 0x04 || hdr[1] == 0x08));

    if (ends_with_ci_lok(doc_path, ".rtf")) return is_rtf;
    if (ends_with_ci_lok(doc_path, ".wpd")) return is_wpd || is_ole2;
    if (ends_with_ci_lok(doc_path, ".cdr")) return is_riff || is_zip;
    if (ends_with_ci_lok(doc_path, ".abw")) return is_xml_or_html;
    if (ends_with_ci_lok(doc_path, ".vsdx") || ends_with_ci_lok(doc_path, ".sxw") ||
        ends_with_ci_lok(doc_path, ".sxi") || ends_with_ci_lok(doc_path, ".sxc") ||
        ends_with_ci_lok(doc_path, ".sxd")) {
        return is_zip;
    }
    if (ends_with_ci_lok(doc_path, ".pages") || ends_with_ci_lok(doc_path, ".key") ||
        ends_with_ci_lok(doc_path, ".numbers")) {
        return is_zip;
    }
    // .doc, .dot, .ppt, .pps, .xls, .xlt, .pub, .vsd
    return is_ole2 || is_zip || is_rtf || is_xml_or_html || is_old_ms_word || is_old_biff;
}

std::string format_xxh128_hex(XXH128_hash_t h) {
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(h.high64),
                  static_cast<unsigned long long>(h.low64));
    return std::string(buf, 32);
}

std::string doc_stamp_key(const std::string& doc_path, const FileStamp& stamp) {
    XXH3_state_t* st = XXH3_createState();
    if (!st) return "fallback";
    XXH3_128bits_reset(st);
    XXH3_128bits_update(st, doc_path.data(), doc_path.size());
    uint64_t meta[4] = {
        stamp.size,
        static_cast<uint64_t>(stamp.modified_ns),
        stamp.device,
        stamp.inode
    };
    XXH3_128bits_update(st, meta, sizeof(meta));
    XXH128_hash_t digest = XXH3_128bits_digest(st);
    XXH3_freeState(st);
    return format_xxh128_hex(digest);
}

fs::path lok_cache_root() {
    return fs::path(get_picexplore_cache_dir(true)) / "lok_cache";
}

std::string find_executable_dir() {
#if defined(__linux__)
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return fs::path(buf).parent_path().string();
    }
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t sz = sizeof(buf);
    if (_NSGetExecutablePath(buf, &sz) == 0) {
        std::error_code ec;
        return fs::canonical(buf, ec).parent_path().string();
    }
#endif
    return {};
}

bool is_exec_file(const fs::path& p) {
#if !defined(_WIN32)
    std::error_code ec;
    return fs::is_regular_file(p, ec) && !ec && access(p.c_str(), X_OK) == 0;
#else
    std::error_code ec;
    return fs::is_regular_file(p, ec) && !ec;
#endif
}

std::string find_lok_helper_binary() {
    if (const char* env = std::getenv("PICEXPLORE_LOK_HELPER"); env && env[0]) {
        if (is_exec_file(env)) return env;
    }

    const std::string exe_dir = find_executable_dir();
    if (!exe_dir.empty()) {
        // Check same directory as picexplore (and parent dir when running tests from build/tests/)
        const fs::path candidates[] = {
            fs::path(exe_dir) / "picexplore-lok-helper",
            fs::path(exe_dir).parent_path() / "picexplore-lok-helper",
            fs::path(exe_dir) / "libexec" / "picexplore-lok-helper"
        };
        for (const auto& c : candidates) {
            if (is_exec_file(c)) return c.string();
        }
    }

    if (const char* path_env = std::getenv("PATH")) {
        std::string_view sv(path_env);
        size_t start = 0;
        while (start <= sv.size()) {
            size_t end = sv.find(':', start);
            std::string_view dir = (end == std::string_view::npos) ? sv.substr(start) : sv.substr(start, end - start);
            if (!dir.empty()) {
                fs::path cand = fs::path(dir) / "picexplore-lok-helper";
                if (is_exec_file(cand)) return cand.string();
            }
            if (end == std::string_view::npos) break;
            start = end + 1;
        }
    }
    return {};
}

bool has_lok_shared_lib(const fs::path& prog_dir) {
    std::error_code ec;
    if (!fs::is_directory(prog_dir, ec)) return false;
#if defined(__APPLE__)
    return fs::is_regular_file(prog_dir / "libmergedlo.dylib", ec) ||
           fs::is_regular_file(prog_dir / "libsofficeapp.dylib", ec);
#elif defined(_WIN32)
    return fs::is_regular_file(prog_dir / "mergedlo.dll", ec) ||
           fs::is_regular_file(prog_dir / "sofficeapp.dll", ec);
#else
    return fs::is_regular_file(prog_dir / "libmergedlo.so", ec) ||
           fs::is_regular_file(prog_dir / "libsofficeapp.so", ec);
#endif
}

std::string find_libreoffice_program_dir() {
    if (const char* env = std::getenv("PICEXPLORE_LO_PATH"); env && env[0]) {
        if (has_lok_shared_lib(env)) return env;
    }

    const char* known_dirs[] = {
        "/usr/lib/libreoffice/program",
        "/usr/lib64/libreoffice/program",
        "/usr/local/lib/libreoffice/program",
        "/opt/libreoffice/program",
        "/snap/libreoffice/current/lib/libreoffice/program",
        "/Applications/LibreOffice.app/Contents/Frameworks"
    };
    for (const char* d : known_dirs) {
        if (has_lok_shared_lib(d)) return d;
    }

    // Resolve `soffice` symlink on PATH
    if (const char* path_env = std::getenv("PATH")) {
        std::string_view sv(path_env);
        size_t start = 0;
        while (start <= sv.size()) {
            size_t end = sv.find(':', start);
            std::string_view dir = (end == std::string_view::npos) ? sv.substr(start) : sv.substr(start, end - start);
            if (!dir.empty()) {
                fs::path cand = fs::path(dir) / "soffice";
                std::error_code ec;
                if (fs::exists(cand, ec)) {
                    fs::path real_p = fs::canonical(cand, ec);
                    if (!ec && has_lok_shared_lib(real_p.parent_path())) {
                        return real_p.parent_path().string();
                    }
                }
            }
            if (end == std::string_view::npos) break;
            start = end + 1;
        }
    }
    return {};
}

bool find_cached_odf_file(const fs::path& base_no_ext, std::string& out_path) {
    static const char* exts[] = {".odt", ".odp", ".ods", ".odg"};
    std::error_code ec;
    for (const char* ext : exts) {
        fs::path cand = base_no_ext.string() + ext;
        if (fs::is_regular_file(cand, ec) && !ec && fs::file_size(cand, ec) > 0) {
            out_path = cand.string();
            return true;
        }
    }
    return false;
}

void prune_lok_cache_if_needed(const std::string& keep_stem) {
    const fs::path root = lok_cache_root();
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return;

    struct Entry {
        fs::path path;
        fs::file_time_type mtime;
        uint64_t bytes = 0;
    };
    std::vector<Entry> items;
    uint64_t total = 0;
    for (const auto& e : fs::directory_iterator(root, ec)) {
        if (!e.is_regular_file(ec)) continue;
        uint64_t sz = e.file_size(ec);
        total += sz;
        items.push_back(Entry{e.path(), e.last_write_time(ec), sz});
    }
    if (total <= MAX_LOK_CACHE_BYTES) return;

    std::sort(items.begin(), items.end(), [](const Entry& a, const Entry& b) {
        return a.mtime < b.mtime;
    });
    for (const auto& item : items) {
        if (total <= (MAX_LOK_CACHE_BYTES * 3) / 4) break;
        if (item.path.stem().string() == keep_stem) continue;
        fs::remove(item.path, ec);
        total = (total > item.bytes) ? (total - item.bytes) : 0;
    }
}

} // namespace

struct LokDocumentBridge::Impl {
    std::mutex mutex;
    std::condition_variable idle_cv;
    bool stopping = false;
    bool availability_checked = false;
    std::string helper_path;
    std::string lo_program_dir;

#if !defined(_WIN32)
    pid_t child_pid = -1;
    int to_child_fd = -1;
    int from_child_fd = -1;
    std::string read_buf;
    std::string profile_dir;
    std::chrono::steady_clock::time_point last_used{};
    std::thread idle_thread;

    void kill_child_locked() {
        if (to_child_fd >= 0) { close(to_child_fd); to_child_fd = -1; }
        if (from_child_fd >= 0) { close(from_child_fd); from_child_fd = -1; }
        read_buf.clear();
        if (child_pid > 0) {
            // Give child a brief chance to exit cleanly on EOF, then SIGKILL.
            int status = 0;
            bool reaped = false;
            for (int i = 0; i < 15; ++i) {
                pid_t r = waitpid(child_pid, &status, WNOHANG);
                if (r == child_pid || r < 0) { reaped = true; break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (!reaped) {
                kill(child_pid, SIGKILL);
                waitpid(child_pid, &status, 0);
            }
            child_pid = -1;
        }
        if (!profile_dir.empty()) {
            std::error_code ec;
            fs::remove_all(profile_dir, ec);
            profile_dir.clear();
        }
    }

    bool read_line_timeout_locked(std::string& out_line, int timeout_ms, const std::atomic<bool>* cancelled) {
        out_line.clear();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            const size_t nl = read_buf.find('\n');
            if (nl != std::string::npos) {
                out_line = read_buf.substr(0, nl);
                if (!out_line.empty() && out_line.back() == '\r') out_line.pop_back();
                read_buf.erase(0, nl + 1);
                return true;
            }
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            int wait_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            wait_ms = std::min(wait_ms, 100);

            struct pollfd pfd{};
            pfd.fd = from_child_fd;
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, wait_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (pr == 0) continue;
            if (pfd.revents & (POLLERR | POLLNVAL)) return false;

            char tmp[1024];
            ssize_t n = read(from_child_fd, tmp, sizeof(tmp));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            read_buf.append(tmp, static_cast<size_t>(n));
        }
    }

    bool write_all_locked(const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = write(to_child_fd, data.data() + sent, data.size() - sent);
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    bool ensure_child_running_locked(const std::atomic<bool>* cancelled, std::string* error_out) {
        if (child_pid > 0) {
            // Check child hasn't died unexpectedly
            int status = 0;
            pid_t r = waitpid(child_pid, &status, WNOHANG);
            if (r == 0) return true;
            kill_child_locked();
        }

        if (helper_path.empty() || lo_program_dir.empty()) {
            if (error_out) *error_out = "LibreOfficeKit helper or LibreOffice installation not found";
            return false;
        }

        int in_pipe[2] = {-1, -1};
        int out_pipe[2] = {-1, -1};
        if (pipe(in_pipe) != 0) return false;
        if (pipe(out_pipe) != 0) {
            close(in_pipe[0]); close(in_pipe[1]);
            return false;
        }

        static std::atomic<uint64_t> seq{0};
        const fs::path prof = lok_cache_root() /
            ("profile_" + std::to_string(platform::current_process_id()) + "_" + std::to_string(++seq));
        std::error_code ec;
        fs::create_directories(prof, ec);

        pid_t pid = fork();
        if (pid < 0) {
            close(in_pipe[0]); close(in_pipe[1]);
            close(out_pipe[0]); close(out_pipe[1]);
            fs::remove_all(prof, ec);
            return false;
        }

        if (pid == 0) {
            // Child process
            dup2(in_pipe[0], STDIN_FILENO);
            dup2(out_pipe[1], STDOUT_FILENO);
            // Silence LibreOffice stderr noise unless explicitly requested
            if (!std::getenv("PICEXPLORE_LOK_DEBUG")) {
                int devnull = open("/dev/null", O_WRONLY);
                if (devnull >= 0) {
                    dup2(devnull, STDERR_FILENO);
                    close(devnull);
                }
            }
            close(in_pipe[0]); close(in_pipe[1]);
            close(out_pipe[0]); close(out_pipe[1]);

            std::vector<char*> argv;
            argv.push_back(const_cast<char*>(helper_path.c_str()));
            argv.push_back(const_cast<char*>("--lo-path"));
            argv.push_back(const_cast<char*>(lo_program_dir.c_str()));
            argv.push_back(const_cast<char*>("--profile-dir"));
            std::string prof_s = prof.string();
            argv.push_back(const_cast<char*>(prof_s.c_str()));
            argv.push_back(nullptr);
            execv(helper_path.c_str(), argv.data());
            _exit(127);
        }

        // Parent process
        close(in_pipe[0]);
        close(out_pipe[1]);
        fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
        fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);

        child_pid = pid;
        to_child_fd = in_pipe[1];
        from_child_fd = out_pipe[0];
        profile_dir = prof.string();
        read_buf.clear();

        std::string banner;
        if (!read_line_timeout_locked(banner, LOK_INIT_TIMEOUT_MS, cancelled) || banner != "READY") {
            if (error_out) {
                *error_out = banner.rfind("ERR\t", 0) == 0 ? banner.substr(4) : "LibreOfficeKit helper failed to start";
            }
            kill_child_locked();
            return false;
        }

        last_used = std::chrono::steady_clock::now();
        if (!idle_thread.joinable()) {
            idle_thread = std::thread([this]() {
                std::unique_lock<std::mutex> lk(mutex);
                while (!stopping) {
                    if (child_pid <= 0) {
                        idle_cv.wait(lk, [this] { return stopping || child_pid > 0; });
                        continue;
                    }
                    const auto wake_at = last_used + LOK_IDLE_SHUTDOWN;
                    if (std::chrono::steady_clock::now() >= wake_at) {
                        kill_child_locked();
                    } else {
                        idle_cv.wait_until(lk, wake_at);
                    }
                }
            });
        } else {
            idle_cv.notify_one();
        }
        return true;
    }
#endif

    void check_availability_locked() {
        if (availability_checked) return;
        availability_checked = true;
        helper_path = find_lok_helper_binary();
        lo_program_dir = find_libreoffice_program_dir();
    }
};

LokDocumentBridge& LokDocumentBridge::instance() {
    static LokDocumentBridge inst;
    return inst;
}

LokDocumentBridge::LokDocumentBridge() : impl_(new Impl()) {}

LokDocumentBridge::~LokDocumentBridge() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool LokDocumentBridge::is_available() {
#if defined(_WIN32)
    return false;
#else
    std::lock_guard<std::mutex> lk(impl_->mutex);
    impl_->check_availability_locked();
    return !impl_->helper_path.empty() && !impl_->lo_program_dir.empty();
#endif
}

bool LokDocumentBridge::ensure_converted_odf(const std::string& doc_path,
                                             std::string& out_odf_path,
                                             const std::atomic<bool>* cancelled,
                                             std::string* error_out) {
    out_odf_path.clear();
#if defined(_WIN32)
    (void)doc_path; (void)cancelled;
    if (error_out) *error_out = "LibreOfficeKit helper not yet enabled on Windows";
    return false;
#else
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    FileStamp stamp;
    if (!read_file_stamp(doc_path, stamp)) {
        if (error_out) *error_out = "Cannot stat legacy document";
        return false;
    }
    if (!validate_legacy_doc_magic(doc_path)) {
        if (error_out) *error_out = "Unrecognized or damaged legacy document header";
        return false;
    }

    const std::string key = doc_stamp_key(doc_path, stamp);
    const fs::path root = lok_cache_root();
    std::error_code ec;
    fs::create_directories(root, ec);
    const fs::path base_no_ext = root / key;

    // Fast lock-free disk cache check first!
    if (find_cached_odf_file(base_no_ext, out_odf_path)) {
        return true;
    }

    std::lock_guard<std::mutex> lk(impl_->mutex);
    if (impl_->stopping) return false;
    if (cancelled && cancelled->load(std::memory_order_relaxed)) return false;

    // Double-check after acquiring mutex (coalesces concurrent threads hitting the same doc).
    if (find_cached_odf_file(base_no_ext, out_odf_path)) {
        return true;
    }

    impl_->check_availability_locked();
    if (!impl_->ensure_child_running_locked(cancelled, error_out)) {
        return false;
    }

    // Paths containing newlines/tabs cannot safely cross line-oriented IPC.
    if (doc_path.find('\n') != std::string::npos || doc_path.find('\t') != std::string::npos) {
        if (error_out) *error_out = "Unsupported control character in document path";
        return false;
    }

    const std::string req = "CONVERT\t" + doc_path + "\t" + base_no_ext.string() + "\n";
    if (!impl_->write_all_locked(req)) {
        // Helper may have died between calls; respawn once and retry.
        impl_->kill_child_locked();
        if (!impl_->ensure_child_running_locked(cancelled, error_out) ||
            !impl_->write_all_locked(req)) {
            if (error_out) *error_out = "Failed to send request to LibreOfficeKit helper";
            impl_->kill_child_locked();
            return false;
        }
    }

    std::string resp;
    if (!impl_->read_line_timeout_locked(resp, LOK_CONVERT_TIMEOUT_MS, cancelled)) {
        if (error_out) {
            *error_out = (cancelled && cancelled->load(std::memory_order_relaxed))
                ? "Cancelled"
                : "LibreOfficeKit helper timed out or crashed";
        }
        impl_->kill_child_locked();
        return false;
    }

    impl_->last_used = std::chrono::steady_clock::now();
    impl_->idle_cv.notify_one();

    if (resp.rfind("OK\t", 0) == 0 && resp.size() > 3) {
        out_odf_path = resp.substr(3);
        prune_lok_cache_if_needed(key);
        return fs::is_regular_file(out_odf_path, ec) && !ec;
    }

    if (error_out) {
        *error_out = (resp.rfind("ERR\t", 0) == 0) ? resp.substr(4) : "LibreOfficeKit conversion failed";
    }
    return false;
#endif
}

void LokDocumentBridge::shutdown() {
#if !defined(_WIN32)
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        impl_->stopping = true;
        if (impl_->to_child_fd >= 0) {
            const char quit_cmd[] = "QUIT\n";
            if (write(impl_->to_child_fd, quit_cmd, sizeof(quit_cmd) - 1) < 0) {}
        }
        impl_->kill_child_locked();
        impl_->idle_cv.notify_all();
        if (impl_->idle_thread.joinable()) {
            to_join = std::move(impl_->idle_thread);
        }
    }
    if (to_join.joinable()) to_join.join();
#endif
}
