#define LOK_USE_UNSTABLE_API
#include <LibreOfficeKit/LibreOfficeKit.hxx>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

std::string percent_encode_file_url(const std::string& abs_path) {
    std::string url = "file://";
    for (unsigned char c : abs_path) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            url.push_back(static_cast<char>(c));
        } else {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            url += hex;
        }
    }
    return url;
}

void send_line(FILE* proto_out, const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), proto_out);
    std::fputc('\n', proto_out);
    std::fflush(proto_out);
}

std::string sanitize_err(const char* raw) {
    if (!raw || !raw[0]) return "Conversion failed";
    std::string s(raw);
    for (char& c : s) {
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return s;
}

} // namespace

int main(int argc, char* argv[]) {
    std::string lo_path;
    std::string profile_dir;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--lo-path") == 0) {
            lo_path = argv[++i];
        } else if (std::strcmp(argv[i], "--profile-dir") == 0) {
            profile_dir = argv[++i];
        }
    }

    // Isolate the IPC protocol stream on a duplicated stdout descriptor, and redirect
    // fd 1 -> fd 2 so stray LibreOffice stdout messages can never corrupt our IPC pipe.
    const int proto_fd = dup(STDOUT_FILENO);
    if (proto_fd < 0) return 2;
    dup2(STDERR_FILENO, STDOUT_FILENO);
    FILE* proto_out = fdopen(proto_fd, "w");
    if (!proto_out) {
        close(proto_fd);
        return 2;
    }

    if (lo_path.empty()) {
        send_line(proto_out, "ERR\tMissing --lo-path");
        std::fclose(proto_out);
        return 1;
    }

    std::string profile_url;
    if (!profile_dir.empty()) {
        std::error_code ec;
        fs::create_directories(profile_dir, ec);
        profile_url = percent_encode_file_url(profile_dir);
    }

    // Ensure LibreOffice runs strictly headless without touching the user's display server.
    setenv("SAL_USE_VCLPLUGIN", "svp", 1);
    unsetenv("DISPLAY");
    unsetenv("WAYLAND_DISPLAY");

    std::unique_ptr<lok::Office> office(
        lok::lok_cpp_init(lo_path.c_str(), profile_url.empty() ? nullptr : profile_url.c_str()));
    if (!office) {
        send_line(proto_out, "ERR\tFailed to initialize LibreOfficeKit at " + lo_path);
        std::fclose(proto_out);
        return 1;
    }

    send_line(proto_out, "READY");

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (line == "QUIT") {
            send_line(proto_out, "BYE");
            break;
        }
        if (line.rfind("CONVERT\t", 0) != 0) {
            send_line(proto_out, "ERR\tUnknown command");
            continue;
        }

        const size_t tab2 = line.find('\t', 8);
        if (tab2 == std::string::npos || tab2 <= 8 || tab2 + 1 >= line.size()) {
            send_line(proto_out, "ERR\tMalformed CONVERT command");
            continue;
        }
        const std::string src_path = line.substr(8, tab2 - 8);
        const std::string dst_base = line.substr(tab2 + 1);

        const std::string src_url = percent_encode_file_url(src_path);
        std::unique_ptr<lok::Document> doc(office->documentLoad(src_url.c_str()));
        if (!doc) {
            char* lo_err = office->getError();
            std::string msg = sanitize_err(lo_err);
            if (lo_err) office->freeError(lo_err);
            send_line(proto_out, "ERR\t" + msg);
            continue;
        }

        const char* fmt = "odt";
        switch (doc->getDocumentType()) {
            case LOK_DOCTYPE_SPREADSHEET:  fmt = "ods"; break;
            case LOK_DOCTYPE_PRESENTATION: fmt = "odp"; break;
            case LOK_DOCTYPE_DRAWING:      fmt = "odg"; break;
            case LOK_DOCTYPE_TEXT:
            default:                       fmt = "odt"; break;
        }

        const std::string tmp_path = dst_base + ".tmp." + fmt;
        const std::string final_path = dst_base + "." + fmt;
        const std::string tmp_url = percent_encode_file_url(tmp_path);

        const bool saved = doc->saveAs(tmp_url.c_str(), fmt);
        // Release document memory immediately before replying.
        doc.reset();

        if (!saved) {
            char* lo_err = office->getError();
            std::string msg = sanitize_err(lo_err);
            if (lo_err) office->freeError(lo_err);
            std::error_code ec;
            fs::remove(tmp_path, ec);
            send_line(proto_out, "ERR\t" + msg);
            continue;
        }

        std::error_code ec;
        fs::rename(tmp_path, final_path, ec);
        if (ec) {
            fs::remove(tmp_path, ec);
            send_line(proto_out, "ERR\tFailed to finalize converted ODF file");
            continue;
        }

        send_line(proto_out, "OK\t" + final_path);
    }

    // Release profile directory and exit immediately via _exit(0): LibreOffice's
    // in-process global static destructors / ~Office() teardown can deadlock or
    // SIGABRT during shutdown after all converted files have already been finalized.
    if (!profile_dir.empty()) {
        std::error_code ec;
        fs::remove_all(profile_dir, ec);
    }
    std::fflush(proto_out);
    std::fclose(proto_out);
    _exit(0);
}
