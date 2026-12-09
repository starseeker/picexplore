#include "platform.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>

namespace fs = std::filesystem;

namespace platform {

namespace {

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8(std::wstring_view ws) {
    if (ws.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                        out.data(), len, nullptr, nullptr);
    return out;
}

int64_t filetime_to_unix_ns(const FILETIME& ft) {
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t EPOCH_DIFF_100NS = 116444736000000000ULL;
    if (ticks <= EPOCH_DIFF_100NS) return 0;
    return static_cast<int64_t>((ticks - EPOCH_DIFF_100NS) * 100ULL);
}

std::wstring quote_win32_arg(std::string_view arg) {
    const std::wstring w = utf8_to_wide(arg);
    if (!w.empty() && w.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return w;
    }
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : w) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(c);
        }
    }
    if (backslashes > 0) out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

bool wildcard_match_impl(std::string_view pat, std::string_view txt) {
    size_t pi = 0, ti = 0;
    size_t star_pi = std::string_view::npos;
    size_t star_ti = 0;
    while (ti < txt.size()) {
        if (pi < pat.size() && (pat[pi] == '?' ||
            std::tolower(static_cast<unsigned char>(pat[pi])) ==
            std::tolower(static_cast<unsigned char>(txt[ti])))) {
            ++pi;
            ++ti;
        } else if (pi < pat.size() && pat[pi] == '*') {
            star_pi = pi++;
            star_ti = ti;
        } else if (pi < pat.size() && pat[pi] == '[') {
            size_t close = pat.find(']', pi + 1);
            if (close != std::string_view::npos) {
                bool negate = (pi + 1 < close && (pat[pi + 1] == '!' || pat[pi + 1] == '^'));
                size_t k = negate ? pi + 2 : pi + 1;
                unsigned char tc = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(txt[ti])));
                bool matched = false;
                while (k < close) {
                    unsigned char lo = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(pat[k])));
                    if (k + 2 < close && pat[k + 1] == '-') {
                        unsigned char hi = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(pat[k + 2])));
                        if (tc >= lo && tc <= hi) matched = true;
                        k += 3;
                    } else {
                        if (tc == lo) matched = true;
                        ++k;
                    }
                }
                if (negate) matched = !matched;
                if (matched) {
                    pi = close + 1;
                    ++ti;
                    continue;
                }
            }
            if (star_pi != std::string_view::npos) {
                pi = star_pi + 1;
                ti = ++star_ti;
            } else {
                return false;
            }
        } else if (star_pi != std::string_view::npos) {
            pi = star_pi + 1;
            ti = ++star_ti;
        } else {
            return false;
        }
    }
    while (pi < pat.size() && pat[pi] == '*') ++pi;
    return pi == pat.size();
}

} // namespace

uint64_t current_process_id() {
    return static_cast<uint64_t>(GetCurrentProcessId());
}

bool local_time(std::time_t t, std::tm& out) {
    return localtime_s(&out, &t) == 0;
}

bool stat_file(const std::string& path, RawFileStamp& out) {
    out = RawFileStamp{};
    if (path.empty()) return false;
    const std::wstring wpath = utf8_to_wide(path);
    HANDLE h = CreateFileW(
        wpath.c_str(),
        0, // query metadata only (no read access needed, works on locked files too)
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        errno = (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? ENOENT : EIO;
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!ok) return false;

    out.device = static_cast<uint64_t>(info.dwVolumeSerialNumber);
    out.inode = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    out.size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    out.modified_ns = filetime_to_unix_ns(info.ftLastWriteTime);
    out.changed_ns = filetime_to_unix_ns(info.ftCreationTime);
    out.is_regular = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    return true;
}

DirReadStatus read_directory(const std::string& dir_path, std::vector<DirEntry>& entries_out) {
    entries_out.clear();
    if (dir_path.empty()) return DirReadStatus::NOT_FOUND;

    std::wstring search = utf8_to_wide(dir_path);
    if (!search.empty() && search.back() != L'\\' && search.back() != L'/') {
        search.push_back(L'\\');
    }
    search.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(search.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) return DirReadStatus::PERMISSION_DENIED;
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return DirReadStatus::NOT_FOUND;
        return DirReadStatus::IO_ERROR;
    }

    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        DirEntry item;
        item.name = wide_to_utf8(fd.cFileName);
        item.type_known = true;
        item.is_symlink = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        item.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        item.is_reg = !item.is_dir;
        entries_out.push_back(std::move(item));
    } while (FindNextFileW(h, &fd));

    FindClose(h);
    return DirReadStatus::OK;
}

bool wildcard_match(std::string_view pattern, std::string_view text) {
    std::string npat(pattern);
    std::string ntxt(text);
    std::replace(npat.begin(), npat.end(), '\\', '/');
    std::replace(ntxt.begin(), ntxt.end(), '\\', '/');
    return wildcard_match_impl(npat, ntxt);
}

bool expand_glob(const std::string& pattern, std::vector<std::string>& matches_out) {
    matches_out.clear();
    if (pattern.empty()) return false;
    fs::path p(pattern);
    fs::path parent = p.parent_path();
    std::string leaf = p.filename().string();
    if (parent.empty()) parent = ".";
    std::vector<DirEntry> entries;
    if (read_directory(parent.string(), entries) != DirReadStatus::OK) return false;
    for (const auto& e : entries) {
        if (wildcard_match(leaf, e.name)) {
            matches_out.push_back((parent / e.name).lexically_normal().generic_string());
        }
    }
    std::sort(matches_out.begin(), matches_out.end());
    return !matches_out.empty();
}

uint64_t total_memory_bytes() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        return static_cast<uint64_t>(ms.ullTotalPhys);
    }
    return 0;
}

bool is_executable_file(const std::string& path) {
    auto check_one = [](const fs::path& p) -> bool {
        std::error_code ec;
        return fs::exists(p, ec) && !fs::is_directory(p, ec);
    };
    fs::path p(path);
    if (check_one(p)) return true;
    if (!p.has_extension()) {
        for (const char* ext : {".exe", ".cmd", ".bat", ".com"}) {
            if (check_one(fs::path(path + ext))) return true;
        }
    }
    return false;
}

char path_list_separator() {
    return ';';
}

bool spawn_detached(const std::vector<std::string>& args, std::string* error_out) {
    if (args.empty() || args[0].empty()) {
        if (error_out) *error_out = "No command specified.";
        return false;
    }
    std::wstring cmdline;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) cmdline.push_back(L' ');
        cmdline += quote_win32_arg(args[i]);
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmdline.begin(), cmdline.end());
    buf.push_back(L'\0');
    BOOL ok = CreateProcessW(
        nullptr, buf.data(), nullptr, nullptr, FALSE,
        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
        nullptr, nullptr, &si, &pi);
    if (!ok) {
        if (error_out) *error_out = "CreateProcessW failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool open_with_system_default(const std::string& path, std::string* error_out) {
    if (path.empty()) {
        if (error_out) *error_out = "No file path specified.";
        return false;
    }
    std::wstring wpath = utf8_to_wide(path);
    HINSTANCE res = ShellExecuteW(nullptr, L"open", wpath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<intptr_t>(res) <= 32) {
        if (error_out) *error_out = "ShellExecuteW failed.";
        return false;
    }
    return true;
}

bool set_env(const char* name, const char* value) {
    if (!name || !value) return false;
    return _putenv_s(name, value) == 0;
}

void unset_env(const char* name) {
    if (name) _putenv_s(name, "");
}

bool is_device_rotational(uint64_t) {
    return false;
}

DeviceStorageInfo query_device_storage(const std::string& path) {
    DeviceStorageInfo info;
    RawFileStamp st;
    if (stat_file(path, st)) {
        info.device_id = st.device;
    }
    return info;
}

void advise_sequential_read(std::FILE*) {}

DeviceReadGuard::DeviceReadGuard(uint64_t) {}

} // namespace platform
